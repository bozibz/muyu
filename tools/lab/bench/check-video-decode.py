#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-check a single 4K decoding session against real driver counter changes."""
import argparse
import json
import math
from pathlib import Path
import runpy


CODECS = ('hevc-main', 'hevc-main10', 'vp9', 'av1')
MOTION = {
    'vp9': ('ab2b216b120e3d54b7ebff05f5848d106e65df7014fa3f14a389e0a6b8654fb0',
            'b0c9e8dab985fde251250755f6fd9c72eab2b0081a41fd5c0477d6da8c8e1a86', 8310036),
    'av1': ('ab415145c372de58572f2c8521ea7e98380bcd2906e93b32c39f19382d5af49c',
            '3df75334fd0e40dd44f235be19d6a052d93693dc47535b485671c986b636b2f1', 22032667),
}
SESSION_TIMES = ('session_create_ms', 'submit_to_first_output_ms', 'submit_to_last_output_ms',
                 'wait_for_frames_ms', 'session_invalidate_ms')
WATCH = runpy.run_path(str(Path(__file__).with_name('check-video-continuity.py')))
require = WATCH['require']


def count(obj, field):
    value = obj.get(field)
    require(type(value) is int and 0 <= value < 2**64, 'bad counter ' + field)
    return value


def positive(obj, field):
    value = obj.get(field)
    require(type(value) in (float, int) and 0 < value < 2**64 and math.isfinite(value),
            'invalid timing ' + field)
    return value


def delivery(run, frames, warmup, seconds, required):
    """Validate the versioned per-submission results when available."""
    if not required and 'delivery' not in run and not any(f in run for f in SESSION_TIMES):
        return dict(per_frame_delivery_verified=False, pixel_content_verified=False)
    result = run.get('delivery')
    require(isinstance(result, dict) and count(result, 'version') == 1 and
            result.get('complete') is True and result.get('pixel_content_verified') is False,
            'missing or unsupported delivery evidence')
    for field in ('submitted', 'callbacks', 'unique_callbacks', 'validated_frames'):
        require(count(result, field) == frames, 'incomplete delivery ' + field)
    for field in ('missing_callbacks', 'duplicate_callbacks', 'invalid_indices', 'unsubmitted_indices',
                  'sync_error_frames', 'callback_error_frames', 'null_images', 'missing_iosurfaces',
                  'wrong_formats', 'wrong_sizes', 'wrong_planes', 'invalid_timestamps'):
        require(count(result, field) == 0, 'invalid delivery ' + field)
    inversions = count(result, 'completion_inversions')
    require(inversions < frames and count(run, 'surface_planes') == 2 and
            count(run, 'vtpv_dropped_delta') == 0, 'invalid output layout or counters')
    proof = dict(per_frame_delivery_verified=True, pixel_content_verified=False,
                 validated_frames=frames, completion_inversions=inversions)
    if seconds is None:
        return proof
    timings = {}
    for field in SESSION_TIMES:
        value = run.get(field)
        require(type(value) in (int, float) and 0 <= value < 2**64 and math.isfinite(value),
                'invalid session timing ' + field)
        timings[field] = value
    first = timings['submit_to_first_output_ms']
    last = timings['submit_to_last_output_ms']
    require(timings['session_create_ms'] > 0 and 0 < first < last, 'invalid completion interval')
    # The same monotonically increasing clock timestamps both the warmup cutoff
    # and the last callback. Allow for conversion to JSON in ms versus seconds.
    if warmup:
        require(first + 1000 * seconds <= last + 0.001, 'overlapping warmup and steady interval')
    else:
        require(math.isclose(1000 * seconds, last, rel_tol=0, abs_tol=0.001),
                'unexpected warmup interval')
    proof.update(timings)
    return proof


def sample_result(run, frames, codec):
    """A readback run proves sparse samples and frame phase. It cannot report throughput."""
    require(codec in MOTION and frames >= 240 and frames % 120 == 0, 'invalid motion sample loop count')
    timing = ('measured_frames', 'steady_seconds', 'steady_fps',
              *(f'{kind}_{stat}_ms' for kind in ('frame', 'latency') for stat in ('p50', 'p95', 'max')))
    require(run.get('timing_excluded') is True and not any(k in run for k in SESSION_TIMES + timing),
            'sample readback must exclude throughput results')
    source, reference, payload = MOTION[codec]
    require(count(run, 'gop_frames') == 120 and count(run, 'gop_payload_bytes') == payload and
            count(run, 'fps_metadata') == 30 and count(run, 'warmup_frames') == 0, 'wrong input')
    stats = run.get('sample_verification')
    require(isinstance(stats, dict) and stats.get('passed') is True and
            stats.get('full_frame_verified') is False and count(stats, 'version') == 1,
            'missing or invalid sparse pixel evidence')
    require(stats.get('source_sha256') == source and stats.get('reference_sha256') == reference,
            'wrong motion fixture or reference')
    loops = frames // 120
    for k, expected in {
            'reference_frames': 120, 'loops': loops, 'loop_boundaries_matched': loops - 1,
            'compared_frames': frames, 'matched_frames': frames, 'matching_luma_frames': frames,
            'matching_cb_frames': frames, 'matching_cr_frames': frames,
            'sampled_luma_values': 960 * frames, 'sampled_chroma_pairs': 240 * frames,
            'missing_frames': 0, 'read_errors': 0, 'pts_errors': 0, 'luma_mismatches': 0,
            'cb_mismatches': 0, 'cr_mismatches': 0, 'swapped_uv_frames': 0,
            'wrong_phase_frames': 0, 'previous_phase_frames': 0}.items():
        require(count(stats, k) == expected, 'sample check failed ' + k)
    for k in ('first_bad_index', 'first_observed_phase'):
        require(type(stats.get(k)) is int and stats[k] == -1, 'bad frame in sample readback')
    return dict(sampled_pixels_verified=True, full_frame_verified=False,
                matched_frames=frames, source_sha256=source, reference_sha256=reference,
                loop_boundaries_matched=loops-1, sampled_luma_values=960*frames,
                sampled_chroma_pairs=240*frames, timing_excluded=True)


def verify(result, codec, frames, before=None, after=None, *, expected_warmup=None,
           require_delivery=False, verify_samples=False):
    """Accept one decode-only result. Never infer hardware use from the application's ok flag."""
    require(codec in CODECS and type(frames) is int and 2 <= frames <= 2**31-1,
            'expected codec and frame count required')
    require(isinstance(result, dict) and result.get('all_ok') is True, 'application failure')
    hevc = codec.startswith('hevc')
    require(not verify_samples or not hevc, 'only VP9 and AV1 motion fixtures have sample references')
    if hevc:
        require(result.get('mode') == 'decode-ceiling' and 'runs' not in result, 'expected HEVC decode')
        run = result.get('ceiling')
    else:
        runs = result.get('runs')
        require(result.get('mode') == ('ivf-samples' if verify_samples else 'vp9-av1-4k') and isinstance(runs, list) and
                len(runs) == 1 and 'ceiling' not in result, 'require a single VP9 or AV1 run')
        run = runs[0]
    require(isinstance(run, dict) and run.get('ok') is True, 'missing successful run')
    require(run.get('hw_decoder_prop_ok') is True and run.get('hw_decoder_used') is True and
            run.get('surface_is_iosurface') is True, 'unconfirmed hardware or surface')
    ten = codec == 'hevc-main10'
    require(count(run, 'width') == 3840 and count(run, 'height') == 2160 and
            run.get('surface_format') == ('x420' if ten else '420v'), 'wrong resolution or pixel format')
    if hevc:
        depth = 10 if ten else 8
        require(count(run, 'hvcc_profile_idc') == (2 if ten else 1) and
                count(run, 'hvcc_bit_depth_luma') == count(run, 'hvcc_bit_depth_chroma') == depth and
                count(run, 'hvcc_chroma_format') == 1, 'wrong HEVC profile or bit depth')
    else:
        require(run.get('mode') == codec + '-4k', 'wrong codec')
        for name in ('vp9', 'av1'):
            require(count(run, name + '_frames_delta') == (frames if name == codec else 0),
                    'wrong per-run codec counter')
    require(count(run, 'frames_requested') == count(run, 'decoded_frames') == frames,
            'incomplete decode')
    for key in ('decode_status', 'decode_errors', 'dropped_frames', 'first_sync_error',
                'first_cb_error', 'vtpv_errors_delta', 'zc_misses_delta'):
        require(count(run, key) == 0, 'decoder error ' + key)
    require(count(run, 'zc_hits_delta') == frames, 'incomplete zero-copy output')

    a, b, delta = (result.get(k) for k in ('vtpv_before', 'vtpv_after', 'vtpv_delta'))
    require(all(isinstance(x, dict) for x in (a, b, delta)), 'missing VT counters')
    prefix = 'piano-video-vt-'
    for x in (a, b):
        require(x.get('service_present') is True and count(x, prefix+'ready') == 1 and
                count(x, prefix+'quarantine') == 0, 'driver unavailable')
        if ten:
            require(count(x, prefix+'hevc10-enabled') == 1, 'disabled Main10')
        if not hevc:
            require(count(x, prefix+codec+'-enabled') == 1, 'disabled decoder')
    for k, expected in {
            'dec-frames': frames, 'dec-frames-in': frames, 'enc-frames': 0,
            'dec-sessions': 1, 'enc-sessions': 0, 'zc-hits': frames, 'zc-misses': 0,
            'errors': 0, 'refused': 0, 'dropped': 0,
            'vp9-frames': frames if codec == 'vp9' else 0,
            'av1-frames': frames if codec == 'av1' else 0}.items():
        reported = count(delta, k.replace('-', '_') + '_delta')
        require(reported == count(b, prefix+k) - count(a, prefix+k) == expected,
                'unmatched driver delta ' + k)
    warmup = count(run, 'warmup_frames')
    if expected_warmup is not None:
        require(type(expected_warmup) is int and expected_warmup == warmup, 'unexpected warmup')
    proof = dict(codec=codec, decoded=frames, zero_copy=frames,
                 baseline_errors=a[prefix+'errors'], new_errors=0, new_drops=0,
                 new_refusals=0, post_exit_verified=False)
    if verify_samples:
        proof.update(delivery(run, frames, warmup, None, True))
        proof.update(sample_result(run, frames, codec))
    else:
        require('sample_verification' not in run and not run.get('timing_excluded'), 'unexpected sample run')
        measured = count(run, 'measured_frames')
        seconds = positive(run, 'steady_seconds')
        fps = positive(run, 'steady_fps')
        # A single interval cannot substantiate both the median and the tail.
        require(measured >= 2 and measured + warmup == frames and
                math.isclose(measured / seconds, fps, rel_tol=1e-6), 'invalid duration or rate')
        for field in ('frame', 'latency'):
            p50, p95, maximum = (positive(run, field + '_' + x + '_ms') for x in ('p50','p95','max'))
            require(p50 <= p95 <= maximum, 'invalid timing distribution')
        proof.update(measured=measured, steady_fps=fps, frame_p95_ms=run['frame_p95_ms'],
                     frame_max_ms=run['frame_max_ms'])
        proof.update(delivery(run, frames, warmup, seconds, require_delivery))
    require((before is None) == (after is None), 'supply both observation windows')
    if before is not None:
        start, end = WATCH['records'](before), WATCH['records'](after)
        timing = WATCH['check'](start, end, 0, frames)
        for observed, source in ((start[0], a), (end[-1], b)):
            for k in ('enc-frames', 'dec-frames', 'dropped', 'refused', 'errors', 'quarantine', 'ready'):
                require(observed[k] == source[prefix+k], 'nonmatching window ' + k)
            if ten:
                require(observed['decoder'] == 1, 'disabled Main10 in observation')
        proof.update(timing)
        proof.update(WATCH['retirement'](start, end, 0, frames))
        require(proof['interrupts'] > 0, 'missing hardware interrupts')
        require(proof['post_retire_ms'] >= 60000, 'require 60 seconds after retirement')
        proof['post_exit_verified'] = True
    return proof


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('result', type=Path)
    parser.add_argument('--codec', choices=CODECS, required=True)
    parser.add_argument('--frames', type=int, required=True)
    parser.add_argument('--warmup', type=int, help='require the requested number of discarded frames')
    parser.add_argument('--require-delivery', action='store_true',
                        help='require unique callbacks and validated output metadata on every submission')
    parser.add_argument('--verify-samples', action='store_true',
                        help='check motion fixture samples instead of a throughput run')
    parser.add_argument('--before', type=Path)
    parser.add_argument('--after', type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(verify(json.loads(args.result.read_text()), args.codec, args.frames,
                                args.before.read_text() if args.before else None,
                                args.after.read_text() if args.after else None,
                                expected_warmup=args.warmup, require_delivery=args.require_delivery,
                                verify_samples=args.verify_samples), indent=2))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
