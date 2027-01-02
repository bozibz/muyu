#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check a video-watch trace separately from the application's success flag."""
import argparse
import json
import math
from pathlib import Path
import re


def require(ok, reason):
    if not ok:
        raise ValueError(reason)


def parse(text):
    def one(pattern):
        matches = re.findall(pattern, text, re.M)
        require(len(matches) == 1, 'missing or ambiguous field ' + pattern)
        return matches[0]

    def field(key):
        return one(r'^[ \t|]*"' + re.escape(key) + r'" = (.+)$')

    def numeric(key):
        value = field(key)
        require(re.fullmatch(r'[0-9]{1,20}', value), 'bad counter ' + key)
        return int(value)

    require(field('muyu-sensors-state') == '"streaming"' and field('TelemetryValid') == 'Yes',
            'sensor or power observations unavailable')
    require(field('muyu-display-phase') == '"active"' and numeric('piano-dpu-frame-stalls') == 0,
            'display not ready')
    stats = {k: numeric('piano-video-vt-' + k)
             for k in ('ready', 'quarantine', 'errors', 'dropped', 'refused', 'enc-frames', 'dec-frames')}
    require(stats['ready'] == 1 and stats['quarantine'] == 0, 'video driver not ready')
    ms = [int(v.split(' ', 1)[0][3:]) for v in text.splitlines()
          if re.match(r'^ms=\d+( |$)', v) and ' low_ms=' not in v]
    require(len(ms) == 1, 'missing or ambiguous uptime')
    policy = one(r'^machdep\.piano_video_enc_10bit: ([01])$')
    decoder = numeric('piano-video-vt-hevc10-enabled')
    require(decoder in (0, 1), 'missing decoder policy')
    boot = one(r'^kern\.boottime: \{ sec = (\d+), usec = (\d+) \}.*$')
    window = one(r'^([0-9]+)$')
    epoch = int(one(r'^epoch=([0-9]+)$'))
    require(0 < int(boot[0]) <= epoch and 0 <= int(boot[1]) < 1000000, 'bad boot timestamp')
    require(int(window) > 0 and ms[0] > 0, 'bad process or uptime')
    result = dict(boot=boot, window=window, epoch=epoch,
                  ms=ms[0], encoder=int(policy), decoder=decoder, **stats)
    # Older images have no lifecycle sysctl. Keep their ordinary continuity
    # checks usable, but never infer a successful retirement from absence.
    life = re.findall(r'^us=.*$', text, re.M)
    if life:
        require(len(life) == 1, 'ambiguous video lifecycle')
        result['lifecycle'] = life[0]
    return result


def records(text):
    chunks = re.split(r'(?m)(?=^epoch=)', text)
    require(not chunks[0].strip(), 'unexpected data before first observation')
    return [parse(chunk) for chunk in chunks[1:]]


def retirement(before, after, encoded, decoded):
    """Require clean close and power-off across an already validated, isolated workload."""
    require(len(before) == 1 and len(after) == 31, 'incomplete retirement trace')
    keys = set('us enc enc_rc dec dec_rc off_start off off_rc armed a2h wd storm'.split())

    def lifecycle(sample):
        words = sample.get('lifecycle', '').split()
        require(all(re.fullmatch(r'[a-z0-9_]+=-?[0-9]{1,20}', s) for s in words), 'bad lifecycle token')
        v = {k: int(n) for k, n in (s.split('=') for s in words)}
        require(len(words) == len(v) and keys <= v.keys(), 'incomplete or duplicate lifecycle fields')
        require(all(0 <= v[k] <= v['us'] for k in ('enc', 'dec', 'off_start', 'off')), 'invalid event time')
        require(v['armed'] in (0, 1) and all(v[k] >= 0 for k in ('wd', 'storm', 'a2h')), 'bad interrupt state')
        require(abs(v['us'] // 1000 - sample['ms']) < 2000, 'stale lifecycle sample')
        return v

    origin = previous = lifecycle(before[0])
    for sample in after:
        v = lifecycle(sample)
        require(v['us'] > previous['us'] and v['a2h'] >= previous['a2h'], 'nonmonotonic lifecycle')
        require(all(v[k] >= previous[k] for k in ('enc', 'dec', 'off_start', 'off')), 'event time went backwards')
        require(all(v[k] == origin[k] for k in ('wd', 'storm')), 'watchdog or interrupt storm')
        require(not (v['enc_rc'] or v['dec_rc'] or v['off_rc']), 'failed close or power-off')
        previous = v
    end = previous
    require(not end['armed'], 'interrupt still armed')
    for key, frames in [('enc', encoded), ('dec', decoded)]:
        if frames:
            require(end[key] > origin['us'], 'no new ' + key + ' close')
        else:
            require(end[key] == origin[key], 'unexpected ' + key + ' close')
    if decoded:
        require(end['dec'] <= end['off_start'] <= end['off'] < end['us'], 'decoder retirement incomplete')
    # The encoder has its own synchronous close. Its completion must not
    # depend on an old decoder's idle timer or an earlier power-off.
    return dict(retired=True, interrupts=end['a2h'] - origin['a2h'],
                idle_us=end['off_start'] - end['dec'] if decoded else None,
                power_off_us=end['off'] - end['off_start'] if decoded else None,
                post_retire_ms=(end['us'] - max(end['off'], end['enc'])) // 1000)


def check(before, after, encoded, decoded, main10_playback_only=False):
    require(encoded >= 0 and decoded >= 0 and encoded + decoded > 0, 'expected frame counts required')
    require(len(before) == 1 and len(after) == 31, 'incomplete observation window')
    origin = before[0]
    if main10_playback_only:
        require((origin['encoder'], origin['decoder']) == (0, 1), 'Main10 policy mismatch')
    for sample in after:
        for key in ('boot', 'window', 'encoder', 'decoder', 'errors', 'dropped', 'refused'):
            require(sample[key] == origin[key], 'changed ' + key)
        require(sample['enc-frames'] - origin['enc-frames'] == encoded, 'encode count mismatch')
        require(sample['dec-frames'] - origin['dec-frames'] == decoded, 'decode count mismatch')
    require(after[0]['ms'] > origin['ms'] and after[0]['epoch'] >= origin['epoch'], 'observation order')
    require(abs(after[0]['ms'] - origin['ms'] - 1000 * (after[0]['epoch'] - origin['epoch'])) <= 2000,
            'workload clocks disagree')
    for a, b in zip(after, after[1:]):
        require(1500 <= b['ms'] - a['ms'] <= 6500, 'gap or counter reset')
        require(1 <= b['epoch'] - a['epoch'] <= 8, 'wall time changed')
    span = after[-1]['ms'] - after[0]['ms']
    require(60000 <= span <= 110000, 'post-work interval outside bounds')
    require(abs(span - 1000 * (after[-1]['epoch'] - after[0]['epoch'])) <= 2000, 'inconsistent clocks')
    return dict(samples=len(after), elapsed_ms=span, encoded=encoded, decoded=decoded,
                main10_encode=bool(origin['encoder']), main10_decode=bool(origin['decoder']),
                same_boot=True, same_window_server=True, baseline_errors=origin['errors'],
                new_errors=0, new_drops=0, new_refusals=0)


def main10_result(before, after, encoded, decoded, result, *, encode_only=False, verify_x420=False):
    """Bind one Main10 workload to the independently observed VT counters."""
    proof = check(before, after, encoded, decoded)
    require(proof['main10_encode'] and (encode_only or proof['main10_decode']), 'Main10 policy mismatch')
    require(encoded > 0 and decoded == (0 if encode_only else encoded), 'unexpected Main10 frame counts')
    mode = 'main10-encode-only' if encode_only else 'hevc-10bit-enc'
    require(isinstance(result, dict) and result.get('all_ok') is True and
            result.get('mode') == mode, 'missing Main10 result')
    r = result.get('hevc_10bit')
    require(isinstance(r, dict) and r.get('ok') is True, 'unsuccessful Main10 result')
    require(r.get('pixel_format') == 'x420' and r.get('hvcc_profile_idc') == 2 and
            r.get('hvcc_bit_depth_luma') == r.get('hvcc_bit_depth_chroma') == 10, 'not a Main10 bitstream')
    units = ('encoder',) if encode_only else ('encoder', 'decoder')
    require(r.get('encoder_id') == 'paravirtualized:com.unixnu.pianovideo.encoder.hevc' and
            all(r.get('hw_' + unit + flag) is True for unit in units
                for flag in ('_used', '_prop_ok')), 'hardware codec unconfirmed')
    require(r.get('frames_requested') == r.get('encoded_frames') == encoded and r.get('decoded_frames') == decoded and
            r.get('encode_errors') == r.get('decode_errors') == r.get('dropped_frames') == 0,
            'incomplete application frame counts')
    require(bool(r.get('decode_skipped')) == encode_only, 'decode mode mismatch')
    if encode_only:
        require(not verify_x420 and r.get('hw_decoder_used') is False, 'unexpected decoder')
    if verify_x420 or r.get('async_finish') or r.get('verified_x420_frames'):
        fractional = r.get('frames_with_low_luma_bits')
        require(not encode_only and r.get('verified_x420_frames') == decoded and
                type(fractional) is int and 0 < fractional <= decoded, 'x420 sample evidence missing')
        require(r.get('finish_status') == 0, 'asynchronous finish failed')
        proof.update(sampled=decoded, frames_with_low_luma_bits=fractional, async_finish=bool(r.get('async_finish')))
        if 'matching_luma_frames' in r:
            count = r.get('sampled_luma_values')
            mean = r.get('mean_absolute_luma_error')
            require(r['matching_luma_frames'] == decoded and type(count) is int and count >= decoded,
                    'missing samples or stale synthetic frame')
            require(type(mean) in (float, int) and math.isfinite(mean) and 0 <= mean <= 1023, 'invalid luma error')
            proof.update(matching_frames=decoded, sampled_luma_values=count, mean_absolute_luma_error=mean)
        if any(k in r for k in ('matching_chroma_frames', 'sampled_chroma_pairs', 'frames_with_low_cb_bits',
                                'frames_with_low_cr_bits', 'mean_absolute_cb_error', 'mean_absolute_cr_error')):
            pairs = r.get('sampled_chroma_pairs')
            require('matching_frames' in proof and type(r.get('matching_chroma_frames')) is int and
                    r['matching_chroma_frames'] == decoded and type(pairs) is int and pairs >= decoded,
                    'missing chroma samples or stale/interchanged channels')
            proof.update(matching_chroma_frames=decoded, sampled_chroma_pairs=pairs)
            for channel in ('cb', 'cr'):
                low, error = 'frames_with_low_' + channel + '_bits', 'mean_absolute_' + channel + '_error'
                require(type(r.get(low)) is int and 0 < r[low] <= decoded, 'missing low bits in ' + channel)
                require(type(r.get(error)) in (int, float) and 0 <= r[error] <= 1023, 'invalid error for ' + channel)
                proof.update({low: r[low], error: r[error]})
    for key, sample in [('vtpv_before', before[0]), ('vtpv_after', after[-1])]:
        q = result.get(key)
        require(isinstance(q, dict), 'missing ' + key)
        for field in ('ready', 'quarantine', 'errors', 'dropped', 'refused', 'enc-frames', 'dec-frames'):
            require(q.get('piano-video-vt-' + field) == sample[field], key + ' mismatch ' + field)
    proof.update(format='x420', profile=2, bit_depth=10, hardware_roundtrip=not encode_only)
    return proof


def main10_roundtrip(before, after, encoded, decoded, result):
    return main10_result(before, after, encoded, decoded, result)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('before', type=Path)
    parser.add_argument('after', type=Path)
    parser.add_argument('--encoded', type=int, required=True, help='hardware encode output delta')
    parser.add_argument('--decoded', type=int, required=True, help='hardware decode output delta')
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument('--main10-playback-only', action='store_true')
    mode.add_argument('--main10-roundtrip', type=Path, metavar='RESULT_JSON',
                      help='require the hardware encoder, decoder, Main10 hvcC and matching VT counters')
    mode.add_argument('--main10-encode-only', type=Path, metavar='RESULT_JSON',
                      help='require Main10 hardware encoding with zero decoder frames')
    parser.add_argument('--verify-x420', action='store_true',
                        help='require sampled luma precision from the diagnostic round trip')
    parser.add_argument('--verify-chroma', action='store_true',
                        help='also require matching luma and ordered, sampled Cb and Cr for every decoded frame')
    parser.add_argument('--require-retirement', action='store_true',
                        help='require lifecycle evidence through codec close and decoder power-off')
    args = parser.parse_args()
    try:
        inputs = (records(args.before.read_text()), records(args.after.read_text()), args.encoded, args.decoded)
        if (args.verify_x420 or args.verify_chroma) and not args.main10_roundtrip:
            parser.error('sample verification requires --main10-roundtrip')
        evidence = args.main10_roundtrip or args.main10_encode_only
        if evidence:
            proof = main10_result(*inputs, json.loads(evidence.read_text()),
                                  encode_only=bool(args.main10_encode_only), verify_x420=args.verify_x420 or args.verify_chroma)
            if args.verify_chroma:
                require(proof.get('matching_chroma_frames') == args.decoded, 'missing chroma evidence')
        else:
            proof = check(*inputs, args.main10_playback_only)
        if args.require_retirement:
            proof.update(retirement(*inputs))
        print(json.dumps(proof, indent=2))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
