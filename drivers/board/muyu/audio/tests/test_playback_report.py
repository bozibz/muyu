#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Test synthetic playback counters. Optionally also check the fake worker's saved plist."""
import argparse
from contextlib import redirect_stderr, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import plistlib
import struct
import tempfile

import playback_report as checker


def fixture(n=200, *, wide=True, eq=False, drc=True, complete=True, frames=480,
            wall=42000, cpu=18000):
    """Uniform periods. The ring is physical-slot order, even after u32 wrap."""
    total = n * frames
    d = dict(Complete=complete, GraphError=0, UndoErrors=0, ReturnedPeriods=(n + 8) & 0xffffffff,
             StaleCompletions=0, MaxReturnUs=10001, MeasuredPeriods=n, MeasuredFrames=total,
             MissingFrames=n * (480 - frames), ShortPeriods=n if frames < 480 else 0,
             EqFrames=total if eq else 0, DrcFrames=total if drc else 0,
             HighPrecisionFrames=total if wide and (eq or drc) else 0,
             InputPeak=2300 if total else 0, EqPeak=2300 if total else 0,
             OutputPeak=1800 if total else 0, EqSoftClipSamples=0, FullScaleSamples=0,
             CompressedFrames=0, CeilingFrames=0, MinGainQ15=32768)
    for kind, ns in (('Wall', wall), ('Cpu', cpu)):
        d['Render' + kind + 'MaxNs'] = ns if n else 0
        d['Render' + kind + 'TotalNs'] = ns * n
        d['Render' + kind + 'Overruns'] = n if ns > 10000000 else 0
    if n:
        flags = (int(eq) | int(drc) << 1 | int(frames < 480) << 2 |
                 int(wall > 10000000) << 3 | int(cpu > 10000000) << 4 |
                 int(bool(d['HighPrecisionFrames'])) << 5)
        blob = bytearray(min(n, 128) * 16)
        for i in range(max(0, n - 128), n):
            struct.pack_into('<IIIHH', blob, (i % 128) * 16, i & 0xffffffff,
                             min(wall // 1000, 0xffffffff), min(cpu // 1000, 0xffffffff), frames, flags)
        d['TimingV1'] = bytes(blob)
    return {'PlaybackLast' + k: v for k, v in d.items()}


def changed(data, **fields):
    return dict(data, **{'PlaybackLast' + k: v for k, v in fields.items()})


def store(path, obj, fmt=plistlib.FMT_BINARY):
    path.write_bytes(plistlib.dumps(obj, fmt=fmt))
    return path


def run(*paths):
    out, err = StringIO(), StringIO()
    with redirect_stdout(out), redirect_stderr(err):
        try:
            code = checker.main([str(p) for p in paths])
        except SystemExit as exc:
            code = exc.code
    assert 'private-marker' not in out.getvalue() + err.getvalue()
    return code, json.loads(out.getvalue()) if out.getvalue() else None


def synthetic(root):
    a = root / 'private-marker-first.plist'
    b = root / 'private-marker-second.plist'
    for n in (1, 127, 128, 129, 200, 2**32 - 1, 2**32, 2**32 + 37):
        obj = checker.report(store(a, fixture(n)))
        assert obj['session']['frames'] == n * 480
        assert obj['recent']['periods'] == min(n, 128)
        assert obj['recent']['wall']['p95_us'] == 42
        assert obj['recent']['cpu']['p99_us'] == 18
        assert not obj['notices']

    base = fixture()
    named = dict(base, IOClass='MuyuAudioBackend', IOName='private-marker',
                 IORegistryEntryChildren=[{'private-marker': b'no user fields in the report'}])
    other = dict(base, IOClass='MuyuAudioBackendOther')
    assert run(store(a, [other, named], plistlib.FMT_XML))[0] == 0
    assert run(store(a, [dict(base, IORegistryEntryName='MuyuAudioBackend')]))[0] == 0
    assert run(store(a, [dict(base, IOObjectClass='MuyuAudioBackend')]))[0] == 0
    for bad in ([named, named], [other], [base], [[named]], other, {}, 'not a dictionary'):
        assert run(store(a, bad))[0] == 2
    for bad in (b'<plist><dict>', b'bplist00', b'not a plist'):
        a.write_bytes(bad)
        assert run(a)[0] == 2

    # Exact threshold vs one nanosecond over: same recorded microseconds.
    for duration in (9999999, 10000000, 10000001, 10000999, 10001000, 2**32 * 1000):
        obj = checker.report(store(a, fixture(3, wall=duration, cpu=duration)))
        for k in ('cpu', 'wall'):
            assert obj['session'][k]['over_budget_periods'] == (3 if duration > 10000000 else 0)
            assert obj['recent'][k]['saturated_periods'] == (3 if duration >= 2**32 * 1000 else 0)

    # One long interval and one short input outside the retained tail.
    old = changed(base, MeasuredFrames=200*480 - 240, MissingFrames=240, ShortPeriods=1,
                  DrcFrames=200*480 - 240, HighPrecisionFrames=200*480 - 240,
                  RenderWallMaxNs=15000000, RenderWallTotalNs=199*42000 + 15000000,
                  RenderWallOverruns=1, StaleCompletions=1)
    obj = checker.report(store(a, old))
    assert obj['recent']['short_periods'] == 0 and obj['session']['short_periods'] == 1
    assert obj['recent']['wall']['over_budget_periods'] == 0
    assert obj['session']['wall']['over_budget_periods'] == 1
    assert 'stale-completions' in obj['notices']
    short = checker.report(store(a, fixture(2, frames=100)))
    assert short['recent']['missing_frames'] == 760 and short['recent']['high_precision_frames'] == 200
    assert run(store(a, fixture(2, frames=0)))[0] == 1
    assert run(store(a, fixture(0, complete=False)))[0] == 1
    assert run(store(a, changed(base, Complete=False, GraphError=4, UndoErrors=2)))[0] == 1

    dsp = changed(fixture(5, eq=True), CompressedFrames=23, CeilingFrames=7,
                  MinGainQ15=29000, EqSoftClipSamples=10, EqPeak=29000)
    assert checker.report(store(a, dsp))['session']['ceiling_frames'] == 7
    rails = changed(fixture(5, drc=False), FullScaleSamples=2, OutputPeak=32768,
                    InputPeak=32768, EqPeak=32768)
    assert 'full-scale-output' in checker.report(store(a, rails))['notices']

    small = fixture(3)
    for key in small:
        broken = dict(small)
        del broken[key]
        assert run(store(a, broken))[0] == 2, key
    for bad in (changed(small, MeasuredPeriods=True), changed(small, Complete=1),
                changed(small, InputPeak=40000), changed(small, EqPeak=1234),
                changed(small, RenderWallMaxNs=41000), changed(small, RenderWallMaxNs=43000),
                changed(small, RenderWallTotalNs=125999), changed(small, RenderCpuTotalNs=60000),
                changed(small, RenderWallOverruns=1), changed(small, RenderCpuOverruns=1),
                changed(small, StaleCompletions=-1), changed(small, MissingFrames=4),
                changed(small, ShortPeriods=1), changed(small, GraphError=1),
                changed(small, UndoErrors=1), changed(small, ReturnedPeriods=1),
                changed(small, HighPrecisionFrames=0), changed(small, EqFrames=1),
                changed(small, MinGainQ15=32000), changed(small, CeilingFrames=1),
                changed(small, EqSoftClipSamples=1), changed(small, FullScaleSamples=1),
                changed(dsp, EqSoftClipSamples=4801), changed(dsp, CeilingFrames=24),
                changed(dsp, CompressedFrames=2401), changed(rails, FullScaleSamples=0),
                changed(base, HighPrecisionFrames=128*480 - 1), changed(base, DrcFrames=199*480 + 1),
                changed(old, MissingFrames=481, MeasuredFrames=200*480 - 481),
                changed(old, RenderWallOverruns=75), changed(small, TimingV1=b'\\x00'),
                changed(fixture(0, complete=False), TimingV1=b'')):
        assert run(store(a, bad))[0] == 2

    # Wrong slot order, duplicate or old sequence, bad lengths/flags and
    # width claimed when all processing was bypassed.
    wire = base['PlaybackLastTimingV1']
    for data in (wire[16:] + wire[:16], wire[:-1], wire + wire[:16], wire[:16] * 128):
        assert run(store(a, changed(base, TimingV1=data)))[0] == 2
    for offset, fmt, value in ((0, 'I', 0), (4, 'I', 10001), (8, 'I', 10001),
                               (12, 'H', 481), (12, 'H', 200), (14, 'H', 32),
                               (14, 'H', 64), (14, 'H', 38), (14, 'H', 42)):
        bad = bytearray(wire)
        struct.pack_into('<' + fmt, bad, offset, value)
        assert run(store(a, changed(base, TimingV1=bytes(bad))))[0] == 2

    ordinary = fixture(wide=False)
    modern = changed(fixture(eq=True), O81EqFrames=200 * 480)
    assert checker.report(store(a, modern))['session']['o81_eq_frames'] == 200 * 480
    assert run(store(a, changed(modern, O81EqFrames=1)))[0] == 2
    assert run(store(a, fixture(eq=True, wide=False)), store(b, modern))[0] == 1
    assert run('--compare-profile', a, b)[0] == 1  # precision must agree
    assert run('--compare-profile', store(a, fixture(eq=True)), b)[0] == 0
    assert run('--compare-profile', b, a)[0] == 0
    assert run('--compare-profile', b, b)[0] == 1
    assert run('--compare-profile', store(a, fixture()), b)[0] == 1
    assert run('--compare-profile', a)[0] == 2
    store(a, ordinary)
    rc, result = run(a, store(b, base))
    assert rc == 0 and result['comparison']['matched']
    for mismatch in (ordinary, fixture(201), fixture(drc=False, eq=True),
                     fixture(eq=True), fixture(complete=False), fixture(frames=479)):
        rc, result = run(a, store(b, mismatch))
        assert rc == 1 and not result['comparison']['matched']
    print('playback report: XML, binary, 32-bit wrap, retained tail, 10 ms boundary, mode and failure checks passed')


def worker(path):
    item = checker.report(path)
    s = item['session']
    assert s['complete'] and s['periods'] > 128 and s['frames'] == 480 * s['periods']
    assert s['eq'] == 'none' and s['drc'] == 'all' and s['high_precision'] == 'all'
    assert not s['full_scale_tdm_samples'] and not s['eq_soft_clip_stereo_samples']
    assert not s['cpu']['over_budget_periods'] and not s['wall']['over_budget_periods']
    assert item['recent']['periods'] == 128
    print('playback report: worker plist and last 128 records agree')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('worker_plist', type=Path, nargs='?')
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        synthetic(Path(tmp))
    if args.worker_plist:
        worker(args.worker_plist)
