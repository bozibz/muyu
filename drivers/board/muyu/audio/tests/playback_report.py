#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check one saved MuyuAudioBackend plist or compare two playback sessions.

0 means consistent, complete evidence (and compatible comparison conditions).
1 means an incomplete session or unmatched comparison. 2 means invalid input.
Only counters are exported. No device access, audio, file names or identifiers.
"""
import argparse
import json
from pathlib import Path
import plistlib
import struct
from xml.parsers.expat import ExpatError

PERIOD = 480
RATE = 48000
BUDGET_NS = PERIOD * 1_000_000_000 // RATE
CAPACITY = 128
U32 = (1 << 32) - 1
UNITY = 32768
KNEE = 28672
EVENT = struct.Struct('<IIIHH')
EQ, DRC, SHORT, OVER_WALL, OVER_CPU, WIDE = (1, 2, 4, 8, 16, 32)
BACKEND = 'MuyuAudioBackend'


def require(ok, message):
    if not ok:
        raise ValueError(message)


def read_backend(path):
    # The direct, reduced form may have no registry metadata. For a list,
    # require an unambiguous exact class/name match at the top level.
    try:
        with Path(path).open('rb') as file:
            obj = plistlib.load(file)
    except (OSError, ValueError, TypeError, OverflowError, IndexError, KeyError,
            EOFError, ExpatError, RecursionError, struct.error, plistlib.InvalidFileException) as exc:
        raise ValueError('cannot read playback plist') from exc

    def identity(node):
        for key in ('IOObjectClass', 'IOClass', 'IORegistryEntryName'):
            if key in node:
                return node[key]
        return None

    if isinstance(obj, list):
        matches = [node for node in obj if isinstance(node, dict) and identity(node) == BACKEND]
        require(len(matches) == 1, 'expected exactly one top-level MuyuAudioBackend')
        obj = matches[0]
    require(isinstance(obj, dict) and identity(obj) in (None, BACKEND), 'wrong playback service')
    return obj


def decode_ring(data, periods):
    count = min(periods, CAPACITY)
    require(type(data) is bytes and len(data) == count * EVENT.size, 'invalid TimingV1 length or type')
    events = []
    for seq in range(periods - count, periods):
        # The producer exports physical slots, without rotating the ring.
        wire, wall, cpu, frames, flags = EVENT.unpack_from(data, (seq % CAPACITY) * EVENT.size)
        require(wire == (seq & U32), 'stale or misplaced TimingV1 sequence')
        require(not flags & ~(EQ | DRC | SHORT | OVER_WALL | OVER_CPU | WIDE), 'unknown event flag')
        require(frames <= PERIOD and bool(flags & SHORT) == (frames < PERIOD), 'invalid short period')
        require(not flags & WIDE or (frames and flags & (EQ | DRC)), 'wide path without processed frames')
        events.append((wall, cpu, frames, flags))
    return events


def timing(events, periods, name, get):
    column, bit = (1, OVER_CPU) if name == 'Cpu' else (0, OVER_WALL)
    prefix = 'Render' + name
    total = get(prefix + 'TotalNs')
    maximum = get(prefix + 'MaxNs')
    over = get(prefix + 'Overruns')
    earlier = periods - len(events)
    tail_over = sum(bool(e[3] & bit) for e in events)
    extra = over - tail_over
    require(0 <= extra <= earlier, name + ' overrun count disagrees with ring')
    require((maximum > BUDGET_NS) == bool(over), name + ' maximum disagrees with overrun count')
    require(maximum <= total <= periods * maximum, name + ' total out of range')

    # The flags are derived before truncating ns to us. A 10000 us entry
    # can be exactly on budget or up to 999 ns over it. UINT32_MAX saturates.
    lo_sum = hi_sum = 0
    cost_of_max = None

    def include(n, low, high):
        nonlocal lo_sum, hi_sum, cost_of_max
        if not n:
            return
        require(low <= high, name + ' timing inconsistent with flags or maximum')
        lo_sum += n * low
        hi_sum += n * high
        if high == maximum:
            delta = maximum - low
            cost_of_max = delta if cost_of_max is None else min(cost_of_max, delta)

    include(extra, BUDGET_NS + 1, maximum)
    include(earlier - extra, 0, min(BUDGET_NS, maximum))
    for e in events:
        us = e[column]
        low = us * 1000
        high = maximum if us == U32 else min(maximum, low + 999)
        if e[3] & bit:
            low = max(low, BUDGET_NS + 1)
        else:
            high = min(high, BUDGET_NS)
        include(1, low, high)
    require(not periods or cost_of_max is not None, name + ' maximum not present')
    require(lo_sum + (cost_of_max or 0) <= total <= hi_sum, name + ' total inconsistent with event durations')
    times = sorted(e[column] for e in events)
    whole = dict(total_ns=total, max_ns=maximum, mean_ns=total / periods if periods else None,
                 over_budget_periods=over)
    tail = dict(over_budget_periods=tail_over, saturated_periods=times.count(U32))
    for percentile in (50, 95, 99, 100):
        key = 'max_us' if percentile == 100 else f'p{percentile}_us'
        tail[key] = times[(len(times) * percentile - 1) // 100] if times else None
    return whole, tail


def mode(frames, total):
    if not total:
        return 'unknown'
    return 'all' if frames == total else 'partial' if frames else 'none'


def report(path):
    node = read_backend(path)

    def get(field, bits=64):
        value = node.get('PlaybackLast' + field)
        lo = -(1 << 31) if field == 'GraphError' else 0
        require(type(value) is int and lo <= value < (1 << bits), 'invalid or missing ' + field)
        return value

    complete = node.get('PlaybackLastComplete')
    require(type(complete) is bool, 'invalid or missing completion flag')
    periods = get('MeasuredPeriods')
    graph_error = get('GraphError', 32)
    undo_errors = get('UndoErrors', 32)
    returned = get('ReturnedPeriods', 32)
    stale = get('StaleCompletions', 32)
    gap = get('MaxReturnUs')
    require(not complete or (periods and not graph_error and not undo_errors),
            'completion conflicts with graph status or empty measurement')
    # Returned periods include priming silence, and are a 32-bit counter.
    # Only compare when no rollover is in reach. A render is not a DSP ACK.
    if complete and periods <= U32 // 2:
        require(returned >= periods, 'fewer returns than measured periods')
    if not periods:
        require('PlaybackLastTimingV1' not in node, 'ring survived an empty measurement')
    events = decode_ring(node.get('PlaybackLastTimingV1', b''), periods)
    frames, missing, short = get('MeasuredFrames'), get('MissingFrames'), get('ShortPeriods')
    eq, drc, wide = get('EqFrames'), get('DrcFrames'), get('HighPrecisionFrames')
    # The profile is fixed for the graph lifetime. Snapshots predating
    # this field could only select the original EQ.
    o81 = get('O81EqFrames') if 'PlaybackLastO81EqFrames' in node else 0
    require(o81 in (0, eq), 'invalid O81 EQ frame count')
    tail = dict(periods=len(events), frames=sum(e[2] for e in events),
                short_periods=sum(bool(e[3] & SHORT) for e in events))
    tail['missing_frames'] = len(events) * PERIOD - tail['frames']
    for key, bit in (('eq_frames', EQ), ('drc_frames', DRC), ('high_precision_frames', WIDE)):
        tail[key] = sum(e[2] for e in events if e[3] & bit)
    require(frames + missing == periods * PERIOD, 'frame and padding counts disagree')
    before_short = short - tail['short_periods']
    before_missing = missing - tail['missing_frames']
    require(0 <= before_short <= periods - len(events) and
            before_short <= before_missing <= before_short * PERIOD, 'invalid short or missing counts')
    before_frames = frames - tail['frames']
    prior_eq, prior_drc = eq - tail['eq_frames'], drc - tail['drc_frames']
    prior_wide = wide - tail['high_precision_frames']
    require(0 <= prior_eq <= before_frames and 0 <= prior_drc <= before_frames and
            0 <= prior_wide <= min(before_frames, prior_eq + prior_drc), 'mode counts disagree with ring')
    if not before_short:
        require(not any(v % PERIOD for v in (prior_eq, prior_drc, prior_wide)),
                'mode changed within a full period')

    peaks = [get(k + 'Peak', 32) for k in ('Input', 'Eq', 'Output')]
    require(max(peaks) <= 32768 and (frames or not any(peaks)), 'invalid S16 peak')
    soft, rails = get('EqSoftClipSamples'), get('FullScaleSamples')
    require(soft <= 2 * eq and (not soft or peaks[1] >= KNEE), 'invalid EQ soft-clip count')
    require(eq or peaks[1] == peaks[0], 'bypassed EQ changed peak')
    require(rails <= 4 * frames and bool(rails) == (peaks[2] >= 32767), 'invalid full-scale sample count')
    compressed, ceiling, gain = get('CompressedFrames'), get('CeilingFrames'), get('MinGainQ15', 32)
    require(ceiling <= compressed <= drc and gain <= UNITY and
            bool(compressed) == (gain < UNITY), 'inconsistent DRC gain or frame counts')

    session = dict(complete=complete, graph_error=graph_error, undo_errors=undo_errors,
                   periods=periods, frames=frames, nominal_ms=periods * 10,
                   missing_frames=missing, short_periods=short, eq_frames=eq, drc_frames=drc,
                   high_precision_frames=wide, o81_eq_frames=o81, eq=mode(eq, frames), drc=mode(drc, frames),
                   high_precision=mode(wide, frames), input_peak=peaks[0], eq_peak=peaks[1],
                   output_peak=peaks[2], full_scale_tdm_samples=rails, eq_soft_clip_stereo_samples=soft,
                   compressed_frames=compressed, ceiling_frames=ceiling, min_gain_q15=gain,
                   returned_periods_u32=returned, stale_completions_u32=stale, max_return_gap_us=gap)
    for name in ('Cpu', 'Wall'):
        session[name.lower()], tail[name.lower()] = timing(events, periods, name, get)
    notices = []
    for flag, count in (('incomplete', not complete), ('no-input-frames', not frames),
                        ('short-periods', short), ('stale-completions', stale),
                        ('full-scale-output', rails), ('eq-soft-clip', soft),
                        ('cpu-over-budget', session['cpu']['over_budget_periods']),
                        ('wall-over-budget', session['wall']['over_budget_periods'])):
        if count:
            notices.append(flag)
    return dict(session=session, recent=tail, notices=notices)


def compare(first, second, profile=False):
    a, b = first['session'], second['session']
    checks = {
        'both_complete': a['complete'] and b['complete'],
        'same_nominal_duration': a['periods'] == b['periods'],
        'same_nonempty_frame_count': a['frames'] == b['frames'] and a['frames'] > 0,
        'no_short_periods': not a['short_periods'] and not b['short_periods'],
        'same_fixed_eq': a['eq'] == b['eq'] and a['eq'] in ('all', 'none'),
        'same_fixed_drc': a['drc'] == b['drc'] and a['drc'] in ('all', 'none'),
    }
    if profile:
        checks['eq_enabled'] = a['eq'] == b['eq'] == 'all'
        checks['opposite_profiles'] = bool(a['o81_eq_frames']) != bool(b['o81_eq_frames'])
        checks['same_fixed_precision'] = a['high_precision'] == b['high_precision'] in ('none', 'all')
    else:
        checks['same_speaker_profile'] = a['o81_eq_frames'] == b['o81_eq_frames']
        checks['opposite_precision_modes'] = {a['high_precision'], b['high_precision']} == {'none', 'all'}
    return dict(checks=checks, matched=all(checks.values()),
                unverified=['same input', 'same volume and routing', 'same thermal and power conditions'])


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('first', type=Path)
    parser.add_argument('second', type=Path, nargs='?')
    parser.add_argument('--compare-profile', action='store_true',
                        help='compare complete original and O81 EQ sessions at one precision setting')
    args = parser.parse_args(argv)
    if args.compare_profile and not args.second:
        parser.error('profile comparison needs two sessions')
    try:
        items = [report(args.first)]
        result = dict(rate_hz=RATE, frames_per_period=PERIOD, render_budget_ns=BUDGET_NS,
                      recent_capacity=CAPACITY, measurements=items)
        ok = items[0]['session']['complete'] and bool(items[0]['session']['frames'])
        if args.second:
            items.append(report(args.second))
            result['comparison'] = compare(*items, profile=args.compare_profile)
            ok = result['comparison']['matched']
    except (ValueError, OverflowError) as exc:
        parser.error(str(exc))
    print(json.dumps(result, allow_nan=False, indent=2))
    return 0 if ok else 1


if __name__ == '__main__':
    raise SystemExit(main())
