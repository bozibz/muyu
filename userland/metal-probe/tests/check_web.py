# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic protocol fixtures only. No browser or network activity."""
from copy import deepcopy
from pathlib import Path
import runpy

api = runpy.run_path(str(Path(__file__).resolve().parents[1]/'compare-web.py'))
groups = {'cpu_single':11, 'cpu_multi':7, 'memory':6, 'gpu':6}
policy = dict(version='v2.8', axes={g:dict(ref=100, weight=25) for g in groups},
              base=1, bonus=0, scale=100, renderers=['software'], suite={}, metrics={})
items = {}
for group, count in groups.items():
    tests = []
    for index in range(count):
        key = group+str(index)
        tests.append(dict(key=key, unit='synthetic'))
        policy['metrics'][key] = dict(factor=10, cap=9999)
        items[key] = dict(score=100, unit='synthetic', value=10)
    policy['suite'][group] = tests
policy['metrics']['memory0'] = dict(factor=1000, inverseFloor=5, cap=9999)
scores = {k:100 for k in groups}
scores.update(overall=100, subtests=items)
trial = dict(event='complete', elapsed_ms=120000, scores=scores,
             meta=dict(engine='v2.8',mode='overall',cores=8,webgl=True,gpuName='fixture',
                       secure=True,crypto=True,wasm=True),
             diagnostics=dict(workers=8,sustainedWaves=[1,2,3,4,5]))
assert api['validate'](trial,policy,'overall') == scores


def refuse(action):
    row = deepcopy(trial)
    action(row)
    try:
        api['validate'](row,policy,'overall')
    except ValueError:
        return
    raise AssertionError('accepted an invalid local record')


refuse(lambda d: d['scores']['subtests'].pop('gpu1'))
refuse(lambda d: d['scores']['subtests']['memory0'].update(value=5))
refuse(lambda d: d['scores']['subtests']['gpu1'].update(unit='invalid'))
refuse(lambda d: d['scores']['subtests']['gpu0'].update(value=float('nan')))
refuse(lambda d: d['scores'].update(overall=101))
refuse(lambda d: d['scores'].update(memory=99))
refuse(lambda d: d['meta'].update(secure=False))
refuse(lambda d: d['meta'].update(gpuName='Software Rasterizer'))
refuse(lambda d: d['diagnostics'].update(workers=1))
refuse(lambda d: d['diagnostics']['sustainedWaves'].pop())
refuse(lambda d: d.update(event='partial'))
refuse(lambda d: d.update(proofHash='unexpected'))
refuse(lambda d: d.update(elapsed_ms=-1))
print('Offline WebKit protocol: 30 synthetic rows and 13 rejection cases passed')
