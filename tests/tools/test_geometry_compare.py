#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
from copy import deepcopy
from pathlib import Path
import runpy

probe = runpy.run_path(str(Path(__file__).resolve().parents[2]/'userland/metal-probe/compare-geometry.py'))


def fixture(mode):
    us = 600 if mode == 'off' else 500
    return dict(version=1, smoke=False, mode=mode, device='synthetic', os='test', driver_class='AdrenoDevice',
                bundle='org.muyu.TurnipMetal', geometry_policy=1, width=1024, height=640, frames=96, warmup=24,
                columns=probe['COLUMNS'], results=[
                    dict(name=name, grid=n, triangles=n*n*2*layers, draws=draws, bits=bits, depth=depth,
                         checksums=['a'*16, 'b'*16], samples_us=[[50, us-50, us, us-100] for _ in range(96)])
                    for name, (n, layers, draws, bits, depth) in probe['CASES'].items()])


def test_compare_geometry():
    runs = [fixture(m) for m in probe['ORDER']]
    compare = probe['compare']
    good = compare(runs)['cases']['dense32']
    assert abs(good['wall']['throughput_delta_percent']-20) < 1e-6
    assert abs(good['gpu']['throughput_delta_percent']-25) < 1e-6
    test = deepcopy(runs)
    test[0]['results'][0]['samples_us'][5][3] = None
    assert compare(test)['cases']['dense32']['gpu'] is None
    for change in (lambda f: f.update(device='other'), lambda f: f.update(geometry_policy=0),
                   lambda f: f.update(driver_class='AGX'), lambda f: f.update(mode='gmem'),
                   lambda f: f.update(smoke=True), lambda f: f['results'].reverse(),
                   lambda f: f['results'][0].update(triangles=11),
                   lambda f: f['results'][3].update(checksums=['f'*16, 'd'*16]),
                   lambda f: f['results'][2]['samples_us'].pop(),
                   lambda f: f['results'][0]['samples_us'][0].__setitem__(1, float('nan'))):
        test = deepcopy(runs)
        change(test[2])
        try:
            compare(test)
        except ValueError:
            continue
        raise AssertionError('accepted invalid comparison')
    print('Metal report: matched pairs, GPU time unavailable and 10 rejection scenarios passed')


if __name__ == '__main__':
    test_compare_geometry()
