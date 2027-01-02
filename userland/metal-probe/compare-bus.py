#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pair Triad samples with bracketing confirmed RPMh requests, excluding transitions."""
import argparse
from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import statistics as stats

COLUMNS = ('at_us wall_us observer_us valid ddr_mhz llcc_mhz_x10 stage failures '
           'snapshot_ms mode soc_deci_c e_mhz p_mhz x_mhz e_busy p_busy x_busy').split()
DDR = (547, 768, 1555, 1708, 2092, 2736, 3187, 3686, 4224)
LLCC = (3000, 4665, 6000, 8060, 9330, 10660)
SIZE = 96 * 1024 * 1024


def require(condition, message):
    if not condition:
        raise ValueError(message)


def summary(times):
    times = sorted(times)
    mid = stats.median(times)
    return dict(n=len(times), median_us=mid, p95_us=times[math.ceil(len(times)*.95)-1],
                gb_s=SIZE/1000/mid)


def load(raw):
    require(raw['version'] == 1 and raw['kind'] == 'bus' and raw['smoke'] is False
            and raw['machine'] == 'arm64' and raw['cpus'] == 8, 'expected a full tablet run')
    data = raw['bus']
    require(data['columns'] == COLUMNS and data['warmup'] == 3 and data['samples'] == 192
            and data['vote'] == 'last_accepted_target', 'unknown telemetry layout')
    require([r['workers'] for r in data['runs']] == [1, 8, 2, 4, 4, 2, 8, 1], 'worker order')
    prev = -1
    gen = -1
    mode = None
    counters = Counter()
    pairs, workers, costs, cases = defaultdict(list), defaultdict(list), [], []
    for run in data['runs']:
        w, trace = run['workers'], run['trace']
        require(len(trace) == 196 and run['bytes'] == SIZE and run['oracle'] == 'full_array',
                'wrong working set, sample count or reference')
        prev_vote = None
        rates = []
        for idx, v in enumerate(trace):
            require(len(v) == len(COLUMNS) and all(type(x) in (int, float) and math.isfinite(x)
                                                   for x in v), 'invalid observation')
            t, dt, cost, valid, ddr, llcc, stage, failures, ts, prof, soc, *activity = v
            require(t > prev and cost >= 0 and (dt == 0 if idx == 0 else 0 < dt <= t-prev+1),
                    'clock, latency or initial sample')
            require(valid in (0, 1), 'invalid flag')
            prev = t
            if valid:
                require(ddr in DDR and llcc in LLCC and stage == failures == 0
                        and 0 <= soc < 1070 and prof in (0, 1, 2) and ts >= gen >= -1
                        and all(0 <= x <= 100 for x in activity[3:])
                        and all(0 <= x <= 3100 for x in activity[:3]), 'bad telemetry')
                gen = ts
                if mode is None:
                    mode = prof
                require(prof == mode, 'power mode changed')
            vote = (ddr, llcc) if valid else None
            if idx > data['warmup']:
                costs.append(cost)
                workers[w].append(dt)
                rates.append(dt)
                if vote is None or prev_vote is None:
                    counters['invalid_endpoints'] += 1
                elif vote != prev_vote:
                    counters['transitions'] += 1
                else:
                    counters['matched'] += 1
                    pairs[(w, ddr, llcc)].append(dt)
            prev_vote = vote
        cases.append(dict(workers=w, **summary(rates), first_16=summary(rates[:16]),
                          last_64=summary(rates[-64:])))
    require(counters['matched'] > 0, 'no valid vote pairs')
    return dict(os=raw['os'], mode=mode, interpretation='accepted_targets_not_measured_clocks',
                observer_us=stats.median(costs), sample_counts=dict(counters), runs=cases,
                all_samples=[dict(workers=w, **summary(values)) for w, values in sorted(workers.items())],
                matched=[dict(workers=w, ddr_mhz=d, llcc_mhz=l/10, **summary(values))
                         for (w, d, l), values in sorted(pairs.items())])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('input', type=Path, nargs='+')
    args = parser.parse_args()
    results = [load(json.loads(p.read_text())) for p in args.input]
    require(len(set(r['os'] for r in results)) == 1, 'OS mismatch')
    print(json.dumps(results, indent=2, allow_nan=False))


if __name__ == '__main__':
    main()
