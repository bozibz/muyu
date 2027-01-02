#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check local, offline v2.8 engine outputs. Compare medians, with lower latency counted as better."""
import argparse
import hashlib
import json
import math
import statistics
from pathlib import Path

POLICY = 'c4a3d002b2b2726f85bdcc87b4a5bd15f0ef89444f541cd504b1268b833205ed'


def require(valid, message):
    if not valid:
        raise ValueError(message)


def rules(file):
    source = file.read_bytes()
    require(hashlib.sha256(source).hexdigest() == POLICY, 'unknown policy')
    return json.loads(source[source.index(b'{'):source.rindex(b'}')+1])


def validate(data, policy, mode):
    meta = data['meta']
    require(data['event'] == 'complete' and meta['engine'] == policy['version'] == 'v2.8'
            and meta['mode'] == mode and meta['cores'] == data['diagnostics']['workers'] == 8,
            'unexpected suite, version or worker count')
    require(all(meta[k] is True for k in ('secure', 'crypto', 'wasm', 'webgl')), 'missing WebKit features')
    require(meta['gpuName'] and not any(m in meta['gpuName'].lower() for m in policy['renderers']),
            'missing renderer or software rasterizer')
    require(not data.get('proofHash'), 'not a local record')
    scores = data['scores']
    subtests = scores['subtests']
    groups = list(policy['axes']) if mode == 'overall' else [mode]
    plan = [step for group in groups for step in policy['suite'][group]]
    require(set(subtests) == {step['key'] for step in plan}, 'missing or extra workloads')
    require(0 < data['elapsed_ms'] <= 320000, 'invalid elapsed time')
    for step in plan:
        name = step['key']
        record = subtests[name]
        actual = record['value']
        require(type(actual) in (float, int) and math.isfinite(actual) and actual > 0
                and record['unit'] == step['unit'], 'invalid metric or unit '+name)
        rule = policy['metrics'][name]
        if rule.get('inverseFloor'):
            expected = rule['factor'] / max(actual, rule['inverseFloor'])
        else:
            expected = actual * rule['factor']
        require(record['score'] == max(80, min(round(expected), rule['cap'])), 'bad metric score '+name)

    def mean(keys):
        return round(math.exp(sum(math.log(subtests[key]['score']) for key in keys)/len(keys)))

    for group in groups:
        if group == 'extreme':
            for axis in ('cpu', 'gpu'):
                keys = [k for k in subtests if k.startswith('extreme_'+axis+'_')]
                require(bool(keys) and mean(keys) == scores[axis+'_extreme'], 'bad extreme axis')
            require(scores['extreme'] == round(math.sqrt(scores['cpu_extreme']*scores['gpu_extreme'])),
                    'bad extreme total')
        else:
            require(scores[group] == mean([s['key'] for s in policy['suite'][group]]),
                    'bad axis '+group)
    if mode == 'overall':
        total = math.prod((scores[k]/a['ref'])**(a['weight']/100) for k,a in policy['axes'].items())
        require(policy['bonus'] == 0 and round(total*policy['scale']*policy['base']) == scores['overall'],
                'bad weighted total')
    if mode in ('overall','cpu_multi','extreme'):
        waves = data['diagnostics']['sustainedWaves']
        require(len(waves) == 5 and all(math.isfinite(n) and n > 0 for n in waves), 'incomplete sustained test')
    return scores


def group(files, policy, mode):
    records = [json.loads(p.read_text()) for p in files]
    scores = [validate(record,policy,mode) for record in records]
    require(len(set(d['meta']['gpuName'] for d in records)) == 1, 'renderer changed in group')
    axes = [k for k in scores[0] if k != 'subtests' and scores[0][k] is not None]
    med = statistics.median
    totals = {k: med(s[k] for s in scores) for k in axes}
    cases = {}
    for key,item in scores[0]['subtests'].items():
        raw = [s['subtests'][key]['value'] for s in scores]
        cases[key] = dict(unit=item['unit'], values=raw, median=med(raw),
                          scores=[s['subtests'][key]['score'] for s in scores])
    return dict(metadata=records[0]['meta'], runs=len(scores), axes=totals,
                elapsed_ms=[r['elapsed_ms'] for r in records], cases=cases,
                diagnostics=[r['diagnostics'] for r in records])


def compare(a,b,policy):
    require(a['metadata'] == b['metadata'] and a['cases'].keys() == b['cases'].keys(), 'environment mismatch')
    out = {}
    for key,case in a['cases'].items():
        y = b['cases'][key]
        inv = bool(policy['metrics'][key].get('inverseFloor'))
        change = (y['median']/case['median']-1)*100
        out[key] = dict(raw_pct=change, lower_is_better=inv,
                        ranges_overlap=min(max(case['values']),max(y['values'])) >= max(min(case['values']),min(y['values'])))
    return out


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--policy', type=Path, required=True)
    p.add_argument('--mode', default='overall', choices=['overall','cpu_single','cpu_multi','memory','gpu','extreme'])
    p.add_argument('original', type=Path, nargs='+')
    p.add_argument('--compare', type=Path, nargs='+')
    opts = p.parse_args()
    try:
        policy = rules(opts.policy)
        result = dict(baseline=group(opts.original,policy,opts.mode))
        if opts.compare:
            result['candidate'] = group(opts.compare,policy,opts.mode)
            result['comparison'] = compare(result['baseline'], result['candidate'],policy)
        print(json.dumps(result,indent=2,allow_nan=False,ensure_ascii=False))
    except (OSError, KeyError, TypeError, IndexError, ValueError) as e:
        p.error(str(e))
