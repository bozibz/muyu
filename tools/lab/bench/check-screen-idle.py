#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check screen-idle.sh evidence on a host. No connection or device writes."""
import argparse
import json
import re
from pathlib import Path


def require(ok, message):
    if not ok:
        raise ValueError(message)


def one(text, pattern):
    found = re.findall(pattern, text, re.M)
    require(len(found) == 1, f"expected one {pattern}, found {len(found)}")
    return found[0]


def fields(line, pattern, delimiter):
    values = {}
    for item in line.split(delimiter):
        m = re.fullmatch(pattern, item.strip())
        require(m and m[1] not in values, f"invalid or duplicate field {item}")
        values[m[1]] = int(m[2])
    return values


def sample(text, mode):
    def prop(key):
        return one(text, rf'^[\s|]*"{key}" = (.+)$')

    for key, expected in {
        'TelemetryValid': 'Yes', 'ExternalConnected': 'No', 'AppleRawExternalConnected': 'No', 'IsCharging': 'No',
        'piano-display-power': 'Yes', 'piano-display-scanout': 'Yes', 'muyu-display-phase': '"active"',
        'piano-dpu-panel': '"awake"', 'piano-dpu-idle-bw-failures': '0',
    }.items():
        require(prop(key) == expected, f"unexpected {key}")

    gauge = fields(one(text, r'^\s*"MuyuStandbyGauge" = \{([^{}]+)\}$'), r'"(\w+)"\s*=\s*(\d+)', ',')
    require({'NowMs', 'NowUah', 'NowUv', 'NowBattery', 'NowPort', 'NowCycle', 'Sequence'} <= gauge.keys(),
            'missing fresh battery or USB-port evidence')
    require(gauge['NowBattery'] == 1 and gauge['NowPort'] == 1, 'USB port connected, unknown or reverse-powered')
    epoch = int(one(text, r'^epoch=(\d+)$'))
    require(-1000 <= epoch*1000 - gauge['NowMs'] <= 7000, 'stale battery gauge')
    require(-1 <= epoch - int(prop('UpdateTime')) <= 7, 'stale battery publication')
    q, uv = gauge['NowUah'], gauge['NowUv']
    require(0 < q <= 25000000 and 2500000 <= uv <= 4800000 and
            q // 1000 == int(prop('AppleRawCurrentCapacity')) and uv // 1000 == int(prop('Voltage')),
            'battery units or counter mismatch')

    idle = fields(one(text, r'^idle=(.+)$'), r'(\w+)=(\d+)', ' ')
    require({'ms', 'low_ms', 'generation', 'mode', 'enabled', 'pinned', 'hz', 'drops', 'wakes',
             'failures', 'underruns'} <= idle.keys(), 'incomplete DPU counters')
    require(idle['mode'] == mode and idle['enabled'] == mode and not idle['pinned'], 'idle policy not applied')
    require(idle['hz'] == int(prop('piano-dpu-refresh-hz')) and idle['hz'] in (60, 120),
            'DPU rate not verified or switching at sample time')
    require(not idle['failures'] and (mode or idle['hz'] == 120), 'VFP failure or wrong control rate')
    require(0 <= idle['low_ms'] <= idle['ms'], 'invalid residence counter')
    reduced = prop('piano-dpu-idle-bw-reduced')
    require(reduced in ('Yes', 'No') and (idle['hz'] == 60 or reduced == 'No'), 'invalid display bus vote')
    level = int(one(prop('IODisplayParameters'), r'"brightness"=\{[^}]*"value"=(\d+)'))
    require(level > 0, 'backlight off')
    identity = (one(text, r'^kern.boottime: (.+)$'), one(text, r'^windowserver=(\d+)$'),
                one(text, r'^machdep\.piano_sleep: .*?suspends (\d+) \(aborted (\d+)\)'),
                level, prop('muyu-display-restored'), prop('piano-dpu-late-wakes'), prop('piano-dpu-frame-stalls'),
                idle['underruns'], gauge['Sequence'])
    return dict(epoch=epoch, cycle=gauge['NowCycle'], ms=gauge['NowMs'], uah=q, uv=uv,
                identity=identity, idle=idle, reduced=reduced == 'Yes', frames=int(prop('frames-shown')))


def window(samples, mode, seconds):
    start, end = samples[0], samples[-1]
    total_ms = end['ms'] - start['ms']
    elapsed = end['idle']['ms'] - start['idle']['ms']
    require(abs(total_ms - seconds * 1000) <= 15000 and abs(elapsed - total_ms) <= 10000,
            'window duration or uptime disagrees with gauge')
    energy = 0.0
    for a, b in zip(samples, samples[1:]):
        require(a['idle']['generation'] == b['idle']['generation'], 'manual change, show or policy reset')
        dt = b['idle']['ms'] - a['idle']['ms']
        dl = b['idle']['low_ms'] - a['idle']['low_ms']
        require(0 <= dl <= dt and dt > 0, 'residence counter reset')
        require(all(a['idle'][k] <= b['idle'][k] for k in ('drops', 'wakes')), 'switch counter reset')
        require(0 <= b['frames'] - a['frames'] <= max(5, dt // 2000), 'non-idle frame stream or counter reset')
        energy += (a['uah'] - b['uah']) * (a['uv'] + b['uv']) / 2e9  # uAh * uV -> mWh
    low = (end['idle']['low_ms'] - start['idle']['low_ms']) / elapsed
    require((mode and low >= 0.95) or (not mode and low == 0), 'insufficient verified rate residence')
    drops = end['idle']['drops'] - start['idle']['drops']
    wakes = end['idle']['wakes'] - start['idle']['wakes']
    require(mode or (drops == 0 and wakes == 0), 'unexpected control switches')
    delta = start['uah'] - end['uah']
    require(delta >= 10000, 'not enough battery counter movement')
    # Treat each endpoint as resolving only 1 mAh, even when exported in uAh.
    mv = max(x['uv'] for x in samples)/1000
    return dict(mode=mode, seconds=total_ms / 1000, charge_mah=delta/1000,
                mean_w=energy*3600/total_ms, endpoint_step_w=mv*3.6/total_ms,
                low_fraction=low, drops=drops, wakes=wakes, samples=len(samples),
                reduced_samples=sum(x['reduced'] for x in samples),
                frame_delta=end['frames'] - start['frames'])


def check(folder):
    plan = (folder / 'plan').read_text()
    initial = int(one(plan, r'^initial=([01])$'))
    duration = int(one(plan, r'^seconds=(\d+)$'))
    require(180 <= duration <= 3600, 'invalid requested duration')
    require((folder / 'complete').read_text().strip() == str(initial), 'run did not finish or restore its policy')
    require(re.fullmatch(r'machdep\.piano_dpu_idle_refresh:\s*[01]\s*->\s*' + str(initial),
                         (folder / 'restored').read_text().strip()), 'missing policy restoration')
    all_samples, rows, expected = [], [], set()
    for n, mode in enumerate((0, 1, 1, 0), 1):
        group, tick = [], 0
        while True:
            name = f'{n}-{tick}.txt'
            expected.add(name)
            try:
                data = sample((folder / name).read_text(encoding='utf-8', errors='replace'), mode)
            except ValueError as e:
                raise ValueError(f'{name}: {e}') from e
            group.append(data)
            all_samples.append(data)
            if tick >= duration:
                break
            tick += 60 if duration - tick >= 75 else duration - tick
        rows.append(window(group, mode, duration))
    require({p.name for p in folder.glob('*.txt')} == expected, 'unexpected sample files')
    for a, b in zip(all_samples, all_samples[1:]):
        require(a['identity'] == b['identity'], 'boot, display, brightness, sleep, underrun or stall counters changed')
        require(0 < b['ms'] - a['ms'] <= 85000 and b['cycle'] > a['cycle'] and
                0 < b['epoch'] - a['epoch'] <= 80, 'missing, duplicated or unordered samples')
        require(a['uah'] >= b['uah'], 'charge counter increased')
        require(abs((b['epoch']-a['epoch'])*1000 - (b['idle']['ms']-a['idle']['ms'])) <= 3000,
                'wall clock and monotonic clock disagree')
    control, idle = ((rows[0]['mean_w'] + rows[3]['mean_w']) / 2,
                     (rows[1]['mean_w'] + rows[2]['mean_w']) / 2)
    pairs = [rows[a]['mean_w'] - rows[b]['mean_w'] for a, b in ((0, 1), (3, 2))]
    step = sum(row['endpoint_step_w'] for row in rows)/2
    direction = 'inconclusive'
    if all(x > step for x in pairs):
        direction = 'lower in both pairs'
    elif all(x < -step for x in pairs):
        direction = 'higher in both pairs'
    return dict(brightness=all_samples[0]['identity'][3], windows=rows, control_w=control, idle_w=idle,
                difference_w=control-idle, saving_percent=(control-idle)/control*100, pair_differences_w=pairs,
                gauge_step_w=step, direction=direction,
                limits='Whole-device estimate. Endpoint resolution only, not a confidence interval. USB state checked at samples.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('folder', type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(check(args.folder), indent=2))
    except (OSError, ValueError) as error:
        parser.exit(1, f'REJECTED: {error}\n')
