#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Summarize standalone workload JSON. Refuse mismatched hardware and invalid timings."""
import argparse
import json
import math
from pathlib import Path
import statistics

TASKS = [('alu96', 96, 0, False), ('sfu96', 96, 0, False), ('march32', 32, 0, False),
         ('march80', 80, 0, False), ('march80-early', 80, 0, False), ('linear4', 4, 0, False),
         ('points1', 0, 1, False), ('points4', 4, 1, False), ('sprites', 4, 4, False),
         ('sprites-blend', 4, 4, True)]
DENSE = {735: '21cdb8d4882c3b0f', 8635: '934b2d9ed6c55172'}


def require(ok, error):
    if not ok:
        raise ValueError(error)


def check_times(values, count):
    require(len(values) == count, 'sample count')
    for value in values:
        require(type(value) in (int, float) and math.isfinite(value) and value > 0, 'invalid time')


def summarize(rows):
    wall = [t for one in rows for t in one['wall']]
    gpu = [t for one in rows for t in one['gpu']]
    rate = rows[0]['scale']
    med = statistics.median(wall)
    return dict(n=len(wall), runs=len(rows), unit=rows[0]['units'], median_us=med,
                p95_us=sorted(wall)[math.ceil(len(wall)*0.95)-1], throughput=rate/med,
                run_rates=[rate/statistics.median(r['wall']) for r in rows],
                gpu_us=statistics.median(gpu) if len(gpu) == len(wall) else None,
                pixels=rows[0]['pixels'])


def group(paths, host=False):
    require(paths and len(set(p.resolve() for p in paths)) == len(paths), 'missing or duplicate run')
    profile = None
    cases = {}
    for p in paths:
        d = json.loads(p.read_text())
        kind = d['kind']
        require(kind in ['cpu', 'dense', 'graphics', 'all'] and d['version'] == 1 and d['smoke'] is False, 'run type')
        device = (d['machine'], d['os'], d['cpus'], d.get('device'), d.get('bundle'), d.get('driver_class'), kind)
        identity = (device, d.get('requested_math'))
        if profile is None:
            profile = identity
        require(identity == profile, 'heterogeneous group')

        def record(key, factor, units, times, pixels=None, gpu=False):
            t = [v[1] for v in times] if gpu else times
            hw = []
            if gpu:
                check_times(t, 16 if key.startswith('dense3-') else 32)
                for encode, total, g in times:
                    check_times([encode], 1)
                    require(encode <= total, 'encode longer than wall time')
                    if g is not None:
                        check_times([g], 1)
                        hw.append(g)
            else:
                check_times(t, 15)
            bucket = cases.setdefault(key, [])
            require(not bucket or pixels == bucket[0]['pixels'], 'unstable readback for '+key)
            bucket.append(dict(wall=t, gpu=hw, pixels=pixels, scale=factor, units=units))
        if kind in ['cpu', 'all']:
            cpu = d['cpu']
            require(len(cpu) == 5 and cpu[0]['case'] == 'astar128' and cpu[0]['oracle'] == 'bfs' and
                    cpu[0]['workers'] == 1 and cpu[0]['work'] == 77258 and cpu[0]['unit'] == 'expanded_nodes', 'search')
            record('astar128', cpu[0]['work'], 'MNodes/s', cpu[0]['wall_us'])
            for r, w in zip(cpu[1:], [1, 2, 4, 8]):
                require(r['workers'] == w and r['work'] == 96*1024*1024 and r['unit'] == 'bytes'
                        and r['case'] == 'triad' and r['oracle'] == 'full_array', 'triad')
                record('triad-'+str(w), r['work']/1000, 'GB/s', r['wall_us'])
        if kind != 'cpu':
            require(d['columns'] == ['encode_us','wall_us','gpu_us'], 'columns')
            if not host:
                require('735' in d['device'] and d['bundle'] == 'org.muyu.TurnipMetal'
                        and d['driver_class'] == 'AdrenoDevice', 'expected a physical Muyu Metal result')
        if kind in ['graphics', 'all']:
            require(len(d['graphics']) == len(TASKS), 'missing graphics cases')
            for r, (key, steps, radius, blend) in zip(d['graphics'], TASKS):
                require((r['case'],r['steps'],r['radius'],bool(r['blend'])) == (key,steps,radius,blend), 'case shape')
                require(r['warmup'] == 8 and r['work'] == (65536 if radius else 1048576)
                        and r['unit'] == ('points' if radius else 'pixels'), 'work')
                pix = r['images']
                require(len(pix) == 2 and pix[0]['hash'] != pix[1]['hash'], 'no motion')
                for q in pix:
                    require(1000 <= q['active_pixels'] <= 1048576 and len(q['rgb_sum']) == 3 and
                            len(q['hash']) == 16 and int(q['hash'],16) > 0, 'image evidence')
                record(key,r['work'] if radius else r['work']/1000,
                       'MPoints/s' if radius else 'GPixels/s',r['samples_us'],pix,True)
        if kind in ['dense', 'all']:
            dense = d['dense']
            require(dense['backend'] == 'metal-compute' and dense['hmx_proven'] is False and
                    dense['shape'] == [64,256,256,256,128] and len(dense['seeds']) == 2 and
                    dense['oracle'] == 'double_per_layer', 'dense placement')
            for row, (seed, digest) in zip(dense['seeds'], DENSE.items()):
                require(row['seed'] == seed and row['reference_hash'] == digest and row['checked_per_dispatch'] == 8192
                        and row['work'] == 10485760 and row['warmup'] == 4, 'dense verification')
                record('dense3-'+str(seed),1e6,'batches/s',row['samples_us'],gpu=True)
    return dict(identity=profile,cases={k:summarize(v) for k,v in cases.items()})


def compare(left, right):
    require(left['identity'][0] == right['identity'][0], 'hardware, OS or workloads differ')
    require(left['cases'].keys() == right['cases'].keys(), 'case sets')
    result = {}
    for k, a in left['cases'].items():
        b = right['cases'][k]
        match = a['pixels'] == b['pixels'] if a['pixels'] is not None else None
        result[k] = dict(pixels_match=match, comparable=match is not False,
                         throughput_pct=(b['throughput']/a['throughput']-1)*100 if match is not False else None,
                         p95_pct=(b['p95_us']/a['p95_us']-1)*100 if match is not False else None)
    return result


if __name__ == '__main__':
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('files', type=Path, nargs='+')
    ap.add_argument('--compare', nargs='+', type=Path)
    ap.add_argument('--host', action='store_true',help='permit a developer Mac for offline checks')
    opts = ap.parse_args()
    try:
        results = dict(baseline=group(opts.files, opts.host))
        if opts.compare:
            results['candidate'] = group(opts.compare, opts.host)
            results['comparison'] = compare(results['baseline'],results['candidate'])
        print(json.dumps(results, indent=2, allow_nan=False))
    except (OSError, KeyError, ValueError, TypeError, IndexError) as exc:
        ap.error(str(exc))
