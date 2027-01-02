#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Qualify a saved explicit mic test or stereo WAV. No live audio or device I/O."""
import argparse
import json
import math
from pathlib import Path
import struct
import wave


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_wav(path):
    channels = [dict(frames=0, nonzero=0, sum=0, squares=0, peak=0, clipped=0) for _ in range(2)]
    identical = product = 0
    with wave.open(str(path), 'rb') as audio:
        require((audio.getnchannels(), audio.getsampwidth(), audio.getframerate(), audio.getcomptype())
                == (2, 2, 48000, 'NONE'), 'expected 48 kHz, signed 16-bit stereo PCM')
        while data := audio.readframes(4096):
            require(len(data) % 4 == 0, 'partial stereo frame')
            for left, right in struct.iter_unpack('<hh', data):
                identical += left == right
                product += left * right
                for c, v in zip(channels, (left, right)):
                    c['frames'] += 1
                    c['nonzero'] += v != 0
                    c['sum'] += v
                    c['squares'] += v * v
                    c['peak'] = max(c['peak'], abs(v))
                    c['clipped'] += v in (-32768, 32767)
        require(channels[0]['frames'] == audio.getnframes(), 'truncated PCM data')
    return channels, identical, product


def read_log(path):
    # Reject mixed boots, duplicate blocks and missing end lines. Epoch alone
    # is not unique across boots. Use one isolated window per file.
    rows = []
    with path.open(encoding='utf-8', errors='replace') as f:
        for line in f:
            text = line.partition('muyu mic-test: ')[2].strip()
            if not text.startswith(('ch=', 'stereo ', 'DONE ')):
                continue
            row = {}
            for item in text.split():
                k, sep, v = item.partition('=')
                if not sep:
                    require(item in ('stereo', 'DONE'), 'malformed mic summary')
                    continue
                require(k not in row, 'duplicate field')
                row[k] = v if k in ('ch', 'signal') else int(v)
            rows.append((text.split()[0], row))
            require(len(rows) <= 4, 'multiple test windows')
    require(len(rows) == 4, 'expected L, R, stereo and DONE from one window')
    require([tag for tag, _ in rows] == ['ch=L', 'ch=R', 'stereo', 'DONE'], 'record order')
    require(len({(r['epoch'], r['stamp']) for _, r in rows}) == 1, 'mixed capture windows')
    l, r, pair, done = (record for _, record in rows)
    n = pair['stereo_frames']
    require(n >= 2 * 48000 and pair['complete'] == 1, 'incomplete transport or short window')
    require(pair['short'] == pair['empty'] == done['errors'] == done['dropped'] ==
            done['clkUndo'] == done['graphUndo'] == 0, 'capture or cleanup error')
    require(done['returned'] * 240 == l['frames'] == r['frames'] == n and
            pair['samples'] == done['frames'] == n * 2, 'frame/sample count mismatch')
    for k in ('nonzero', 'clipped'):
        require(l[k] + r[k] == done[k], f'inconsistent {k}')
    require(max(l['peak'], r['peak']) == done['peak'] and
            (l['squares'] + r['squares']) // (2 * n) == done['meanSq'], 'inconsistent summary')
    for c in (l, r):
        require(math.isqrt(c['squares'] // n) == c['rms'], 'inconsistent channel RMS')
    signal = ('silent' if not l['nonzero'] and not r['nonzero'] else
              'left-silent' if not l['nonzero'] else 'right-silent' if not r['nonzero'] else
              'identical' if pair['identical'] == n else 'different')
    require(pair['signal'] == signal, 'inconsistent channel flags')
    return (l, r), pair['identical'], pair['product']


def report(path):
    wav = path.suffix.lower() == '.wav'
    (l, r), identical, product = (read_wav if wav else read_log)(path)
    n = l['frames']
    require(0 < n <= 0xffffffff and 0 <= identical <= n, 'invalid sample window')
    channels = []
    var = []
    for c in (l, r):
        peak, nz, ss = c['peak'], c['nonzero'], c['squares']
        require(0 <= c['clipped'] <= nz <= n and 0 <= peak <= 32768 and
                max(peak * peak, nz) <= ss <= nz * peak * peak and
                abs(c['sum']) <= nz * peak, 'inconsistent channel moments')
        variance = n * ss - c['sum'] ** 2
        require(variance >= 0, 'negative variance')
        var.append(variance)
        channels.append(dict(peak=peak, rms=math.sqrt(ss/n), ac_rms=math.sqrt(variance)/n,
                             dc=c['sum']/n, nonzero=nz, clipped=c['clipped']))
    cov = n * product - l['sum'] * r['sum']
    denom = var[0] * var[1]
    require(cov ** 2 <= denom and product ** 2 <= l['squares'] * r['squares'],
            'invalid cross product')
    require((identical == n) == (l['squares'] + r['squares'] == 2 * product),
            'inconsistent duplicate count')
    correlation = cov / math.sqrt(denom) if denom else None
    issues = []
    if n < 96000:
        issues.append('short-window')
    for tag, c in zip(('left', 'right'), channels):
        if not c['nonzero']:
            issues.append(tag + '-silent')
        elif not c['ac_rms']:
            issues.append(tag + '-dc-only')
        if c['clipped']:
            issues.append(tag + '-clipped')
    if identical == n:
        issues.append('identical')
    elif denom and cov ** 2 == denom:
        issues.append('linearly-dependent')
    return dict(source='wav' if wav else 'self-test', stereo_frames=n, samples=2*n,
                identical_ratio=identical/n, correlation=correlation, left=channels[0],
                right=channels[1], issues=issues)


def separation(left, right, min_db):
    require(math.isfinite(min_db) and min_db > 0, 'positive dB margin required')
    require(left['source'] == right['source'], 'use two WAVs or two self-tests')
    require(not left['issues'] and not right['issues'], 'check both signal reports first')
    def db(a, b):
        return 20 * math.log10(a['ac_rms'] / b['ac_rms'])
    ldb = db(left['left'], left['right'])
    rdb = db(right['right'], right['left'])
    return dict(left_db=ldb, right_db=rdb, required_db=min_db,
                meets_margin=min(ldb, rdb) >= min_db)


def isolation(path):
    """Cross-check the printed classification using the central 72k frames per pass."""
    rows = []
    transfers = []
    for line in path.read_text(encoding='utf-8', errors='replace').splitlines():
        _, kind, text = line.partition('muyu mic-isolation: ')
        if not kind:
            _, kind, text = line.partition('muyu mic-transport: ')
        if not kind:
            continue
        row = {}
        for field in text.split():
            name, _, value = field.partition('=')
            require(name not in row and value.isdecimal(), 'malformed mic isolation row')
            row[name] = int(value)
        (rows if 'mic-isolation' in kind else transfers).append(row)
    if not rows:
        return None
    require(len(rows) == 4 and rows[-1]['windows'] == 3, 'incomplete or repeated isolation run')
    left, _ = read_log(path)[0]
    # Older captures predate per-pass transfer records. If *any* such record
    # exists, require all three and bind it to its matching boot-time stamp.
    if transfers:
        require(len(transfers) == 3, 'incomplete or repeated transport records')
        for i, (t, row) in enumerate(zip(transfers, rows[:3])):
            require(t['pass'] == i and t['epoch'] == row['epoch'] and t['stamp'] == row['stamp'],
                    'transport record from a different capture')
            require(t['initial'] <= 4 and t['first'] == 960 and t['offset'] == 0 and t['complete'] == 1,
                    'incomplete first read or transport')
            require(t['returned'] >= 400 and t['bytes'] == t['returned'] * 960 and
                    (i != 0 or t['returned'] * 240 == left['frames']), 'inconsistent read count')
            require(all(t[k] == 0 for k in ('short', 'firstShort', 'shortBytes', 'empty', 'stale', 'errors')),
                    'partial, stale or failed read')
    ac = []
    for i, row in enumerate(rows[:3]):
        require(row['pass'] == i and row['epoch'] == left['epoch'] + 2*i and row['valid'] == 1,
                'invalid or mixed isolation epochs')
        require((row['stamp'] == left['stamp'] if not i else row['stamp'] >= rows[i-1]['stamp'] + 2000000),
                'mismatched isolation timestamps')
        for flag in ('clipped', 'copied'):
            require(row[flag] in (0, 1) and (not i or row[flag] >= rows[i-1][flag]), 'invalid isolation flags')
        ac.append((row['acL'], row['acR']))
        require(max(ac[-1]) <= 32768, 'out-of-range AC magnitude')

    def maps(l, r):
        return (min(ac[1][l], ac[2][r]) >= 32 and
                min(ac[1][l], ac[2][r]) >= 4 * max(ac[1][r], ac[2][l]))

    code = (3 if rows[2]['clipped'] else 4 if rows[2]['copied'] else 3 if min(ac[0]) < 32 else
            1 if maps(0, 1) else 2 if maps(1, 0) else 3)
    require(code == rows[-1]['result'], 'isolation verdict disagrees with AC levels')
    return dict(result={1: 'mapped', 2: 'reversed', 3: 'inconclusive', 4: 'copied'}[code],
                ac_rms=dict(both=ac[0], amic1=ac[1], amic5=ac[2]), window_frames=72000,
                transport=transfers, route_confirmed=code == 1)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path, help='one window, or the left stimulus for a pair')
    parser.add_argument('--right-stimulus', type=Path)
    parser.add_argument('--require-isolation', action='store_true', help='require the three-pass analogue routing test')
    parser.add_argument('--min-db', type=float, help='required AC RMS margin for each labelled side')
    args = parser.parse_args()
    if (args.right_stimulus is None) != (args.min_db is None):
        parser.error('--right-stimulus and --min-db must be used together')
    try:
        first = report(args.input)
        results = dict(measurements=[first])
        clean = not first['issues']
        result = isolation(args.input) if first['source'] == 'self-test' else None
        if args.require_isolation:
            require(result is not None, 'no isolation evidence in this recording')
        if result:
            results['isolation'] = result
            clean = clean and result['route_confirmed']
        if args.right_stimulus:
            second = report(args.right_stimulus)
            results['measurements'].append(second)
            clean = clean and not second['issues']
            if clean:
                pair = separation(first, second, args.min_db)
                results['paired_stimuli'] = pair
                clean = pair['meets_margin']
        print(json.dumps(results, indent=2, allow_nan=False))
        return 0 if clean else 1
    except (EOFError, OSError, KeyError, OverflowError, ValueError, wave.Error) as err:
        parser.error(f'invalid evidence: {err}')


if __name__ == '__main__':
    raise SystemExit(main())
