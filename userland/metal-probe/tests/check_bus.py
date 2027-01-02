# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline provenance, telemetry, timing and transition checks."""
from copy import deepcopy
from pathlib import Path
import runpy

api = runpy.run_path(str(Path(__file__).resolve().parents[1]/'compare-bus.py'))
load = api['load']
runs = []
for pos, w in enumerate([1, 8, 2, 4, 4, 2, 8, 1]):
    rows = []
    for i in range(196):
        t = (pos*196+i)*6000
        rows.append([t, 0 if not i else 5200 if i < 22 else 2700, 40,
                     int(i != 55), 1555 if i < 22 else 4224, 10660, 0, 0, t//1000,
                     0, 490, 400, 1500, 1900, 20, 50, 70])
    runs.append(dict(workers=w, bytes=api['SIZE'], oracle='full_array', trace=rows))

data = dict(kind='bus', version=1, machine='arm64', cpus=8, os='synthetic', smoke=False,
            bus=dict(columns=api['COLUMNS'], warmup=3, samples=192,
                     vote='last_accepted_target', runs=runs))
ok = load(data)
assert ok['sample_counts'] == dict(matched=189*8, invalid_endpoints=16, transitions=8)
assert len(ok['matched']) == 8 and ok['observer_us'] == 40
assert all(t['median_us'] == (5200 if t['ddr_mhz'] == 1555 else 2700) for t in ok['matched'])
assert all(t['n'] == 384 and 37 < t['gb_s'] < 38 for t in ok['all_samples'])
assert all(t['first_16']['median_us'] == 5200 and t['last_64']['median_us'] == 2700 for t in ok['runs'])


def reject(change):
    bad = deepcopy(data)
    change(bad)
    try:
        load(bad)
    except ValueError:
        return
    raise AssertionError('invalid sample accepted')


for col, value in [(0, 0), (1, 0), (1, 9100), (2, -1), (3, 2), (4, 9999), (5, 5555),
                   (6, 1), (7, 1), (8, 0), (9, 1), (10, -1), (11, 5000), (14, 101),
                   (15, float('inf'))]:
    reject(lambda d: d['bus']['runs'][0]['trace'][23].__setitem__(col, value))
reject(lambda d: d.update(smoke=True))
reject(lambda d: d['bus']['runs'].pop())
reject(lambda d: d['bus']['runs'][0].update(bytes=128))
reject(lambda d: d['bus']['runs'][0]['trace'].pop())
reject(lambda d: d['bus'].update(vote='measured'))
print('Accepted DDR/LLCC endpoints, omitted transitions and 20 rejection cases passed (synthetic)')
