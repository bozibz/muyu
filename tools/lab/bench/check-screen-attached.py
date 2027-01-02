#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check independent, wired screen-on windows. No assumptions about unplugged runtime."""

import argparse
from collections import Counter
import json
from pathlib import Path
import re
from statistics import mean, median


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def signed(value):
    require(-(1 << 63) <= value < 1 << 64, 'out-of-range power')
    return value - (1 << 64) if value >= (1 << 63) else value


def parse(text):
    def one(pattern, default=None):
        matches = re.findall(pattern, text, re.M)
        if not matches and default is not None:
            return default
        require(len(matches) == 1, 'missing or ambiguous ' + pattern)
        return matches[0]

    def prop(name, default=None):
        return one(r'^[ \t|]*"' + re.escape(name) + r'" = (.+)$', default)

    def integer(name, default=None):
        return int(prop(name, default))

    def values(record):
        pairs = re.findall(r'"(\w+)"\s*=\s*(-?\d+)', record)
        require(len(pairs) == len(dict(pairs)), 'duplicate dictionary field')
        return {key: int(x) for key, x in pairs}

    def flag(name):
        value = prop(name)
        require(value in ('Yes', 'No'), 'unexpected boolean ' + name)
        return value == 'Yes'

    gauge = values(prop('MuyuStandbyGauge'))
    readings = values(prop('PowerTelemetryData'))
    # Both date readings are rounded down to whole seconds. In the previous
    # protocol, a long display census between date and ioreg could make a
    # freshly published value appear to be in the future.
    before = int(one(r'^power_begin=(\d+)$'))
    end = int(one(r'^epoch=(\d+)$'))
    require(0 <= end - before <= 2, 'unbounded gauge read')
    age = end * 1000 - gauge['NowMs']
    require(-1000 <= age <= 8000 and -1 <= end - integer('UpdateTime') <= 8, 'stale publication')
    require(flag('TelemetryValid') and gauge['NowCycle'] > 0, 'invalid telemetry')
    require(gauge['NowPort'] == 2 and gauge['NowBattery'] == 0 and flag('ExternalConnected')
            and flag('AppleRawExternalConnected') and one(r'^usb=(\w+)$') == 'active', 'not wired input')
    # Prior captures verified the gadget separately before starting. Require
    # both fields together, and never mix both formats within a run.
    interface = None
    if re.search(r'^(?:usb_if|sensors)=', text, re.M):
        interface = one(r'^usb_if=(.*)$')
        require(re.fullmatch(r'en[0-9]+', interface) and one(r'^sensors=(.*)$') == 'streaming',
                'missing NCM interface or sensor stream')
    require(gauge['NowUah'] > 0 and gauge['NowUah']//1000 == integer('AppleRawCurrentCapacity')
            and 2500000 <= gauge['NowUv'] <= 4800000 and gauge['NowUv']//1000 == integer('Voltage'), 'gauge units')
    require(prop('piano-dpu-panel') == '"awake"' and prop('muyu-display-phase') == '"active"'
            and flag('piano-display-power') and flag('piano-display-scanout'), 'display not active')
    require(integer('ThermalStage') == integer('BusVoteFailures') == integer('Mm0VoteResult') == 0
            and integer('piano-dpu-idle-bw-failures', '0') == 0, 'thermal, bus or display failure')
    rate = integer('piano-dpu-refresh-hz')
    panel = one(r'^idle=(.+)$')
    state = {k:int(v) for k,v in re.findall(r'(\w+)=(\d+)', panel)}
    if panel == 'legacy':
        state = dict(mode=0, hz=120, failures=0, underruns=0, generation=0)
    require(rate in (60,120) and state['hz'] == rate and state['failures'] == 0, 'display transition during capture')
    require(state['mode'] in (0,1), 'unexpected refresh policy')
    if not state['mode']:
        require(rate == 120, 'control must stay at 120 Hz')
    light = int(one(r'"brightness"=\{[^}]*"value"=(\d+)'))
    mnits = int(one(r'"BrightnessMilliNits"=\{[^}]*"value"=(\d+)'))
    require(light > 0 and mnits > 0, 'missing brightness')
    source_mw = readings['SystemPowerIn']
    battery_mw = signed(readings['BatteryPower'])
    load_mw = readings['SystemLoad']
    require(source_mw > 0 and 0 < load_mw < 100000 and abs(source_mw - battery_mw - load_mw) <= 2,
            'invalid system load')
    temp = integer('Temperature') / 100
    require(-40 <= temp <= 90, 'battery temperature')
    burst_flag = prop('muyu-bus-burst', 'No')
    require(burst_flag in ('Yes', 'No'), 'unexpected bus burst flag')
    burst = burst_flag == 'Yes'
    # Old kernels expose only the boolean. They only supported modes 0/1.
    burst_mode = integer('muyu-bus-burst-mode', str(int(burst)))
    require(burst_mode in (0,1,2) and bool(burst_mode) == burst, 'inconsistent bus burst mode')
    return dict(epoch=end, age_ms=age, read_seconds=end-before, sample_ms=gauge['NowMs'], cycle=gauge['NowCycle'],
                sequence=gauge['Sequence'], boot=int(one(r'^kern\.boottime: \{ sec = (\d+)')),
                windowserver=int(one(r'^windowserver=(\d+)$')), charge=flag('IsCharging'), temp_c=temp,
                light=light, millinits=mnits, rate=rate, frames=integer('frames-shown'),
                stalls=integer('piano-dpu-frame-stalls'), late=integer('piano-dpu-late-wakes'),
                restored=integer('muyu-display-restored'), mode=state['mode'], generation=state['generation'],
                underruns=state['underruns'], elapsed=state.get('ms'), low=state.get('low_ms'),
                input_mw=source_mw, battery_mw=battery_mw, load_mw=load_mw,
                ddr_request=integer('BusDdrMHz','0') if flag('BusVoteConfirmed') else 0,
                burst=burst, burst_mode=burst_mode, interface=interface)


def summarize(samples):
    require(len(samples) == 61, '61 samples required')
    first, last = samples[0],samples[-1]
    for key in ('boot','windowserver','sequence','light','millinits','charge','mode','generation',
                'stalls','late','restored','underruns','burst','burst_mode','interface'):
        require(all(s[key] == first[key] for s in samples), 'changed '+key)
    elapsed = (last['sample_ms']-first['sample_ms']) / 1000
    require(575 <= elapsed <= 660, 'invalid time span')
    pairs = list(zip(samples,samples[1:]))
    for a,b in pairs:
        delta = b['epoch'] - a['epoch']
        require(a['cycle'] < b['cycle'] and 0 < b['sample_ms'] - a['sample_ms'] < 45000 and 0 < delta < 45,
                'time gap or repeated sample')
        require(0 <= b['frames'] - a['frames'] <= max(5,delta//2), 'active display')
    low = 0.
    if first['mode']:
        require(all(s['elapsed'] is not None and s['low'] is not None for s in samples), 'missing refresh counts')
        require(all(a['elapsed'] < b['elapsed'] and a['low'] <= b['low'] for a,b in pairs), 'counter rollback')
        span = last['elapsed'] - first['elapsed']
        require(abs(span/1000 - elapsed) <= 10., 'elapsed time drift')
        low = (last['low'] - first['low'])/span
        require(.95 <= low <= 1, 'low refresh residency')

    def watts(key,seq):
        duration = seq[-1]['sample_ms'] - seq[0]['sample_ms']
        return sum((a[key] + b[key]) * (b['sample_ms'] - a['sample_ms'])
                   for a,b in zip(seq,seq[1:])) / (2000*duration)

    return dict(n=len(samples), seconds=elapsed, charging=first['charge'], brightness=first['light'],
                usb_interface=first['interface'], sensor_stream_checked=first['interface'] is not None,
                nits=first['millinits']/1000, temp_c=mean(s['temp_c'] for s in samples),
                policy=first['mode'], burst=first['burst'], burst_mode=first['burst_mode'], low_fraction=low,
                load_w=watts('load_mw',samples), supply_w=watts('input_mw',samples),
                battery_w=watts('battery_mw',samples), median_w=median(s['load_mw'] for s in samples)/1000,
                block_w=[watts('load_mw',samples[i:i+7]) for i in range(0,60,6)],
                max_age_ms=max(s['age_ms']for s in samples), min_age_ms=min(s['age_ms']for s in samples),
                ddr_requests=dict(Counter(s['ddr_request'] or 'unknown' for s in samples)))


def check(root):
    require((root/'status').read_text().strip() == 'done' and (root/'length').read_text().strip()=='600',
            'incomplete capture')
    expected = {str(i)+'.txt' for i in range(0,601,10)}
    require({p.name for p in root.glob('[0-9]*.txt')} == expected,'incomplete or extra sample files')
    return summarize([parse((root/(str(i)+'.txt')).read_text()) for i in range(0,601,10)])


def compare(a,b):
    for key in ('n','brightness','nits','charging','sensor_stream_checked'):
        require(a[key] == b[key], 'mismatched '+key)
    require(abs(a['temp_c']-b['temp_c']) <= 2., 'temperature mismatch')
    for sample in (a,b):
        require(sample['burst_mode'] in (0,1,2) and bool(sample['burst_mode'])==sample['burst'],
                'inconsistent bus burst mode')
    require((a['burst_mode'] != b['burst_mode']) != (a['policy'] != b['policy']), 'change exactly one policy')
    diffs = [y-x for x,y in zip(a['block_w'],b['block_w'])]
    return dict(change_w=b['load_w']-a['load_w'], change_pct=(b['load_w']/a['load_w']-1)*100.,
                blocks_lower=sum(t<0 for t in diffs), block_change_w=diffs)


if __name__ == '__main__':
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('sample',type=Path)
    parser.add_argument('--compare',type=Path)
    opts=parser.parse_args()
    try:
        result = {'baseline': check(opts.sample)}
        if opts.compare:
            result['candidate'] = check(opts.compare)
            result['comparison'] = compare(result['baseline'],result['candidate'])
        print(json.dumps(result,indent=2,allow_nan=False))
    except (ValueError,KeyError,TypeError,OSError) as error:
        parser.error(str(error))
