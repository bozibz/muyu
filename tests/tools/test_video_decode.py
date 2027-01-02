#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A user-space success flag, counter deltas and lifecycle are separate observations."""
import copy
from pathlib import Path
import runpy
import unittest

module = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/lab/bench/check-video-decode.py'))
verify = module['verify']
P = 'piano-video-vt-'


def fixture(codec):
    hevc = codec.startswith('hevc')
    ten = codec == 'hevc-main10'
    run = dict(ok=True, width=3840, height=2160, frames_requested=12, decoded_frames=12,
               hw_decoder_prop_ok=True, hw_decoder_used=True, surface_is_iosurface=True,
               surface_format='x420' if ten else '420v', decode_status=0, decode_errors=0,
               dropped_frames=0, first_sync_error=0, first_cb_error=0, vtpv_errors_delta=0,
               zc_hits_delta=12, zc_misses_delta=0, warmup_frames=2, measured_frames=10,
               steady_seconds=0.05, steady_fps=200, frame_p50_ms=4.9, frame_p95_ms=6,
               frame_max_ms=8, latency_p50_ms=20, latency_p95_ms=25, latency_max_ms=31)
    if hevc:
        run.update(hvcc_profile_idc=2 if ten else 1, hvcc_bit_depth_luma=10 if ten else 8,
                   hvcc_bit_depth_chroma=10 if ten else 8, hvcc_chroma_format=1)
        result = dict(mode='decode-ceiling', ceiling=run)
    else:
        run.update(mode=codec+'-4k', vp9_frames_delta=12 if codec=='vp9' else 0,
                   av1_frames_delta=12 if codec=='av1' else 0)
        result = dict(mode='vp9-av1-4k', runs=[run])
    counts = {'dec-frames': 12, 'dec-frames-in': 12, 'enc-frames': 0, 'dec-sessions': 1,
              'enc-sessions': 0, 'zc-hits': 12, 'zc-misses': 0, 'dropped': 0, 'refused': 0, 'errors': 0,
              'vp9-frames': int(codec == 'vp9')*12, 'av1-frames': int(codec == 'av1')*12}
    a = {P+k:0 for k in counts}
    a.update({P+'ready':1, P+'quarantine':0, P+'hevc10-enabled':1, P+'vp9-enabled':1,
              P+'av1-enabled':1, P+'dec-frames':2, P+'dec-frames-in':2, P+'enc-frames':3,
              P+'errors':1, 'service_present':True})
    b = dict(a)
    for k, v in counts.items():
        b[P+k] += v
    result.update(all_ok=True, vtpv_before=a, vtpv_after=b,
                  vtpv_delta={k.replace('-','_')+'_delta':v for k,v in counts.items()})
    return result


def tracked(codec):
    result = fixture(codec)
    run = result.get('ceiling') or result['runs'][0]
    run.update(surface_planes=2, session_create_ms=45.0, submit_to_first_output_ms=14.0,
               submit_to_last_output_ms=69.0, wait_for_frames_ms=8.0, session_invalidate_ms=35.0,
               vtpv_dropped_delta=0)
    run['delivery'] = dict(version=1, complete=True, submitted=12, callbacks=12, unique_callbacks=12,
                           validated_frames=12, missing_callbacks=0, duplicate_callbacks=0, invalid_indices=0,
                           unsubmitted_indices=0, sync_error_frames=0, callback_error_frames=0, null_images=0,
                           missing_iosurfaces=0, wrong_formats=0, wrong_sizes=0, wrong_planes=0,
                           invalid_timestamps=0, completion_inversions=1, pixel_content_verified=False)
    return result, run


def sampled(codec, n):
    result, run = tracked(codec)
    result['mode'] = 'ivf-samples'
    for key in list(run):
        if key.startswith(('frame_', 'latency_', 'steady_')) or key in module['SESSION_TIMES'] or key == 'measured_frames':
            del run[key]
    for key in ('dec-frames', 'dec-frames-in', 'zc-hits', codec + '-frames'):
        result['vtpv_delta'][key.replace('-', '_') + '_delta'] = n
        result['vtpv_after'][P + key] = result['vtpv_before'][P + key] + n
    for key in ('submitted', 'callbacks', 'unique_callbacks', 'validated_frames'):
        run['delivery'][key] = n
    run[codec + '_frames_delta'] = n
    source, reference, payload = module['MOTION'][codec]
    run.update(timing_excluded=True, warmup_frames=0, gop_frames=120, gop_payload_bytes=payload,
               fps_metadata=30, frames_requested=n, decoded_frames=n, zc_hits_delta=n)
    run['sample_verification'] = dict(
        version=1, passed=True, full_frame_verified=False, reference_frames=120,
        source_sha256=source, reference_sha256=reference, loops=n//120, loop_boundaries_matched=n//120-1,
        compared_frames=n, matched_frames=n, missing_frames=0, read_errors=0, pts_errors=0,
        sampled_luma_values=960*n, sampled_chroma_pairs=240*n, matching_luma_frames=n,
        matching_cb_frames=n, matching_cr_frames=n, luma_mismatches=0, cb_mismatches=0, cr_mismatches=0,
        swapped_uv_frames=0, wrong_phase_frames=0, previous_phase_frames=0,
        first_bad_index=-1, first_observed_phase=-1)
    return result, run


class VideoDecodeTests(unittest.TestCase):
    def test_sparse_pixel_check_separate_from_throughput(self):
        for codec in ('vp9', 'av1'):
            for frames in (240, 7200):
                q, run = sampled(codec, frames)
                with self.subTest(codec=codec, frames=frames):
                    proof = verify(q, codec, frames, verify_samples=True, expected_warmup=0)
                    self.assertTrue(proof['sampled_pixels_verified'])
                    self.assertTrue(proof['per_frame_delivery_verified'])
                    self.assertFalse(proof['full_frame_verified'])
                    self.assertNotIn('steady_fps', proof)
                    self.assertEqual(proof['loop_boundaries_matched'], frames//120-1)
                    with self.assertRaises(ValueError):
                        verify(q, codec, frames)
            for frames in (120, 239, 241, 7199):
                q, _ = sampled(codec, frames)
                with self.assertRaises(ValueError):
                    verify(q, codec, frames, verify_samples=True)
            for field, value in run['sample_verification'].items():
                with self.subTest(codec=codec, field=field):
                    bad, entry = sampled(codec, 7200)
                    entry['sample_verification'][field] = (not value if type(value) is bool else
                                                           '0'*64 if type(value) is str else value+1)
                    with self.assertRaises(ValueError):
                        verify(bad, codec, 7200, verify_samples=True)
            for field, value in (('delivery', {}), ('timing_excluded', False), ('steady_fps', 200),
                                 ('warmup_frames', 1), ('gop_payload_bytes', 0), ('fps_metadata', 60),
                                 ('wait_for_frames_ms', 2), ('sample_verification', False)):
                with self.subTest(codec=codec, field=field):
                    bad, entry = sampled(codec, 240)
                    entry[field] = value
                    with self.assertRaises(ValueError):
                        verify(bad, codec, 240, verify_samples=True)

    def test_delivery_is_optional_only_for_older_output(self):
        for c in ('hevc-main', 'hevc-main10', 'vp9', 'av1'):
            with self.subTest(codec=c):
                self.assertFalse(verify(fixture(c), c, 12)['per_frame_delivery_verified'])
                with self.assertRaises(ValueError):
                    verify(fixture(c), c, 12, require_delivery=True)
                result, run = tracked(c)
                proof = verify(result, c, 12, require_delivery=True)
                self.assertTrue(proof['per_frame_delivery_verified'])
                self.assertFalse(proof['pixel_content_verified'])
                self.assertEqual(proof['completion_inversions'], 1)
                self.assertEqual(proof['validated_frames'], 12)
                self.assertEqual(proof['submit_to_first_output_ms'], 14)
                run.pop('delivery')
                with self.assertRaises(ValueError):
                    verify(result, c, 12)

    def test_invalid_per_frame_results(self):
        for codec in ('hevc-main10', 'av1'):
            source, sample = tracked(codec)
            for k, value in sample['delivery'].items():
                with self.subTest(codec=codec, field=k):
                    result, run = tracked(codec)
                    run['delivery'][k] = (not value if type(value) is bool else
                                          12 if k == 'completion_inversions' else value + 1)
                    with self.assertRaises(ValueError):
                        verify(result, codec, 12)
                    del run['delivery'][k]
                    with self.assertRaises(ValueError):
                        verify(result, codec, 12)
            for k, value in (('surface_planes', 1), ('vtpv_dropped_delta', 1),
                             ('session_create_ms', float('inf')), ('wait_for_frames_ms', -1),
                             ('submit_to_first_output_ms', 65), ('submit_to_last_output_ms', 49),
                             ('session_invalidate_ms', True), ('delivery', None)):
                with self.subTest(codec=codec, field=k):
                    result, run = tracked(codec)
                    run[k] = value
                    with self.assertRaises(ValueError):
                        verify(result, codec, 12)
            self.assertTrue(verify(source, codec, 12)['per_frame_delivery_verified'])

    def test_no_warmup_time_budget(self):
        q, run = tracked('vp9')
        run.update(warmup_frames=0, measured_frames=12, steady_fps=240, submit_to_last_output_ms=50,
                   wait_for_frames_ms=0, session_invalidate_ms=0)
        self.assertTrue(verify(q, 'vp9', 12, expected_warmup=0)['per_frame_delivery_verified'])
        run['submit_to_last_output_ms'] = 51
        with self.assertRaises(ValueError):
            verify(q, 'vp9', 12)

    def test_single_hardware_run(self):
        for c in ('hevc-main','hevc-main10','vp9','av1'):
            q=fixture(c)
            with self.subTest(c):
                result=verify(q,c,12)
                self.assertEqual(result['zero_copy'],12)
                self.assertEqual(result['baseline_errors'],1)
                self.assertFalse(result['post_exit_verified'])
                for other in ('hevc-main','hevc-main10','vp9','av1'):
                    if other != c:
                        with self.assertRaises(ValueError):
                            verify(q,other,12)
                with self.assertRaises(ValueError):
                    verify(q,c,13)

    def test_incomplete_or_misreported_results(self):
        base=fixture('hevc-main10')
        for k,v in [('hw_decoder_used',False),('hw_decoder_prop_ok',1),('surface_format','420v'),
                    ('surface_is_iosurface',False),('hvcc_bit_depth_luma',8),('hvcc_bit_depth_chroma',8),
                    ('hvcc_chroma_format',2),('decoded_frames',11),('warmup_frames',3),
                    ('steady_fps',float('inf')),('steady_seconds',.04),('frame_max_ms',4),
                    ('frame_p95_ms',float('nan')),('latency_p50_ms',-4),('decode_errors',True),
                    ('zc_misses_delta',1),('first_cb_error',1),('dropped_frames',1)]:
            x=copy.deepcopy(base)
            x['ceiling'][k]=v
            with self.subTest(k),self.assertRaises(ValueError):
                verify(x,'hevc-main10',12)
        short = copy.deepcopy(base)
        short['ceiling'].update(measured_frames=1, warmup_frames=11, steady_seconds=0.005)
        with self.assertRaises(ValueError):
            verify(short,'hevc-main10',12)
        with self.assertRaises(ValueError):
            verify(base,'hevc-main10',12,expected_warmup=3)
        self.assertTrue(verify(base,'hevc-main10',12,expected_warmup=2)['steady_fps'])
        for name in ('vtpv_before','vtpv_after','vtpv_delta'):
            for k in base[name]:
                x=copy.deepcopy(base)
                if k in (P+'vp9-enabled',P+'av1-enabled'):
                    continue
                del x[name][k]
                with self.subTest(k),self.assertRaises(ValueError):
                    verify(x,'hevc-main10',12)
        for c in ('vp9','av1'):
            x=fixture(c)
            x['runs']*=2
            with self.assertRaises(ValueError):
                verify(x,c,12)
            x=fixture(c)
            x['vtpv_after'][P+c+'-frames']=11
            with self.assertRaises(ValueError):
                verify(x,c,12)
            x=fixture(c)
            x['runs'][0][c+'_frames_delta']=11
            with self.assertRaises(ValueError):
                verify(x,c,12)

    def test_bind_external_observations(self):
        snapshot=runpy.run_path(str(Path(__file__).with_name('test_video_continuity.py')))['snapshot']
        def trace(offset):
            s=snapshot(offset,3,14 if offset else 2).replace('enc_10bit: 0','enc_10bit: 1')
            return s+f'us={200000000+offset*1000000} enc=0 enc_rc=0 dec={202000000 if offset else 0} dec_rc=0 '+ \
                f'off_start={203500000 if offset else 0} off={203535000 if offset else 0} off_rc=0 armed=0 a2h={offset} wd=0 storm=0\n'
        a,b=trace(0),''.join(trace(i)for i in range(5,66,2))
        x=fixture('hevc-main10')
        self.assertTrue(verify(x,'hevc-main10',12,a,b)['post_exit_verified'])
        for bad in (None,b.replace('armed=0','armed=1'),b.replace('wd=0','wd=1',1),trace(4)):
            with self.assertRaises(ValueError):
                verify(x,'hevc-main10',12,a,bad)
        static_irq = ''.join(trace(i).replace(f'a2h={i} ', 'a2h=0 ') for i in range(5,66,2))
        with self.assertRaises(ValueError):
            verify(x,'hevc-main10',12,a,static_irq)
        # Same 31 points, but the last close is only 59.465 s behind the final observation.
        first = trace(4).replace('off_start=203500000 off=203535000', 'off_start=0 off=0')
        later = ''.join(trace(i).replace('off_start=203500000 off=203535000',
                                         'off_start=204500000 off=204535000') for i in range(6,65,2))
        late = first + later
        with self.assertRaises(ValueError):
            verify(x,'hevc-main10',12,a,late)
        x['vtpv_before'][P+'dec-frames']+=1
        x['vtpv_after'][P+'dec-frames']+=1
        with self.assertRaises(ValueError):
            verify(x,'hevc-main10',12,a,b)


if __name__=='__main__':
    unittest.main()
