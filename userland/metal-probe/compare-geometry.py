#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare four local Metal runs from geometry.sh. No online leaderboard traffic."""
import argparse
import json
import math
from pathlib import Path
import re
from statistics import median

CASES = {
    'dense32': (160, 3, 3, 32, True),
    'dense16': (160, 3, 3, 16, True),
    'split32': (160, 3, 12, 32, True),
    'single32': (160, 1, 1, 32, True),
    'no-depth32': (160, 3, 3, 32, False),
    'small32': (32, 3, 3, 32, True),
}
ORDER = ('off', 'auto', 'auto', 'off')
COLUMNS = ('encode_commit', 'wait', 'wall', 'gpu')


def require(ok, why):
    if not ok:
        raise ValueError(why)


def validate(data, mode):
    require(data['version'] == 1 and data['smoke'] is False and data['mode'] == mode, 'wrong mode or short run')
    require(data['bundle'] == 'org.muyu.TurnipMetal' and data['geometry_policy'] == 1 and
            data['driver_class'] == 'AdrenoDevice', 'expected the geometry-enabled AdrenoDevice')
    require((data['width'], data['height'], data['frames'], data['warmup']) == (1024, 640, 96, 24),
            'different workload or sample count')
    require(tuple(data['columns']) == COLUMNS, 'unknown timing fields')
    results = data['results']
    require([x['name'] for x in results] == list(CASES), 'missing, repeated or reordered workload')
    for x in results:
        name = x['name']
        grid, layers, draws, bits, depth = CASES[name]
        require((x['grid'], x['triangles'], x['draws'], x['bits'], x['depth']) ==
                (grid, grid*grid*layers*2, draws, bits, depth), f'{name}: configuration changed')
        checksums = x['checksums']
        require(len(checksums) == 2 and checksums[0] != checksums[1] and
                all(re.fullmatch('[a-f0-9]{16}', v) for v in checksums), f'{name}: invalid image checksums')
        if name in ('dense16', 'split32'):
            require(checksums == results[0]['checksums'], 'geometry changes pixels')
        require(len(x['samples_us']) == 96, 'missing frames')
        for encode, wait, wall, gpu in x['samples_us']:
            times = [encode, wait, wall] + ([] if gpu is None else [gpu])
            require(all(type(t) in (int, float) and math.isfinite(t) and t > 0 for t in times), 'bad timing')
            require(abs(encode + wait - wall) < .1, 'invalid wall time')
    return results


def compare(runs):
    require(len(runs) == 4, 'expected two AB/BA pairs')
    rows = [validate(d, mode) for d, mode in zip(runs, ORDER)]
    for field in ('device', 'os', 'driver_class'):
        require(len({r[field] for r in runs}) == 1, 'different ' + field)
    for i, name in enumerate(CASES):
        require(len({tuple(row[i]['checksums']) for row in rows}) == 1, f'{name}: off/auto output mismatch')

    def summary(values, triangles):
        m = median(values)
        return {'median_us': m, 'p95_us': sorted(values)[math.ceil(.95*len(values))-1],
                'median_mtris_s': triangles/m}

    report = {}
    for i, name in enumerate(CASES):
        samples = [r[i]['samples_us'] for r in rows]
        triangles = rows[0][i]['triangles']
        result = {}
        for j, label in enumerate(COLUMNS):
            groups = [[s[j] for s in window] for window in samples]
            if any(t is None for window in groups for t in window):
                result[label] = None
                continue
            a, b = groups[0] + groups[3], groups[1] + groups[2]
            result[label] = {'off': summary(a, triangles), 'auto': summary(b, triangles),
                             'pair_deltas_percent': [(median(groups[u])/median(groups[v])-1)*100
                                                     for u, v in ((0, 1), (3, 2))],
                             'throughput_delta_percent': (median(a)/median(b)-1)*100}
            if label in ('encode_commit', 'wait'):
                for key in ('off', 'auto'):
                    del result[label][key]['median_mtris_s']
                del result[label]['pair_deltas_percent'], result[label]['throughput_delta_percent']
        report[name] = result
    return {'device': runs[0]['device'], 'os': runs[0]['os'], 'cases': report,
            'notes': 'Isolated native Metal workload. Positive throughput deltas favor auto. Missing GPU timing is null.'}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    args = parser.parse_args()
    try:
        values = [json.loads((args.directory/f'{i}-{mode}.json').read_text()) for i, mode in enumerate(ORDER, 1)]
        print(json.dumps(compare(values), indent=2, allow_nan=False))
    except (OSError, KeyError, ValueError, TypeError) as error:
        parser.exit(1, f'REJECTED: {error}\n')
