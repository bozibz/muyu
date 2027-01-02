#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""A delivered frame is not a substitute for system continuity."""
from pathlib import Path
import runpy
import unittest

api = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/lab/bench/check-video-continuity.py'))


def snapshot(offset, encoded=3, decoded=14):
    return f'''epoch={1800000200+offset}
kern.boottime: {{ sec = 1800000000, usec = 0 }} date
142
ms={200000+offset*1000}
machdep.piano_video_enc_10bit: 0
   "piano-video-vt-ready" = 1
   "piano-video-vt-quarantine" = 0
   "piano-video-vt-errors" = 1
   "piano-video-vt-dropped" = 0
   "piano-video-vt-refused" = 0
   "piano-video-vt-enc-frames" = {encoded}
   "piano-video-vt-dec-frames" = {decoded}
   "piano-video-vt-hevc10-enabled" = 1
   "TelemetryValid" = Yes
   "muyu-sensors-state" = "streaming"
   "muyu-display-phase" = "active"
   "piano-dpu-frame-stalls" = 0
'''


class VideoContinuityTests(unittest.TestCase):
    before = snapshot(0, 3, 2)
    samples = [snapshot(4 + 2*i) for i in range(31)]

    def verify(self, points, encoded=0, decoded=12):
        return api['check'](api['records'](self.before), api['records'](''.join(points)),
                            encoded, decoded, True)

    def test_preexisting_status_is_not_new(self):
        report = self.verify(self.samples)
        self.assertEqual(report['baseline_errors'], 1)
        self.assertEqual(report['new_errors'], 0)
        self.assertEqual(report['elapsed_ms'], 60000)
        self.assertEqual(report['decoded'], 12)
        self.assertTrue(report['main10_decode'])
        self.assertFalse(report['main10_encode'])
        self.assertNotIn('boot', report)
        self.assertNotIn('window', report)

    def test_continuity_required(self):
        for bad in [[], self.samples[:1], self.samples[:-1], self.samples*2,
                    [self.samples[0], *self.samples[2:], self.samples[1]],
                    [snapshot(i+1) for i in range(31)]]:
            with self.assertRaises(ValueError):
                self.verify(bad)

    def test_mutations(self):
        for original,replacement in [
            ('sec = 1800000000','sec = 1800000011'), ('usec = 0','usec = 900'),
            ('\n142\n','\n119\n'), ('"streaming"', '"active-awaiting-qrtr"'),
            ('"active"', '"unknown"'), ('Valid" = Yes','Valid" = No'),
            ('errors" = 1','errors" = 2'), ('errors" = 1','errors" = 0'),
            ('refused" = 0','refused" = 1'), ('dropped" = 0','dropped" = 1'),
            ('stalls" = 0','stalls" = 1'), ('quarantine" = 0','quarantine" = 1'),
            ('ready" = 1','ready" = 0'), ('dec-frames" = 14','dec-frames" = 13'),
            ('enc-frames" = 3','enc-frames" = 4'), ('enc_10bit: 0','enc_10bit: 1'),
            ('hevc10-enabled" = 1','hevc10-enabled" = 0'), ('ms=222000','ms=223999')
        ]:
            series = self.samples.copy()
            self.assertIn(original, series[9])
            series[9] = series[9].replace(original, replacement)
            with self.subTest(field=original), self.assertRaises(ValueError):
                self.verify(series)
        with self.assertRaises(ValueError):
            self.verify([self.samples[0]+'   "piano-video-vt-errors" = 1\n',*self.samples[1:]])

    def test_transfer_and_policy(self):
        for args in [(1,12),(0,11),(0,0),(-1,12)]:
            with self.assertRaises(ValueError):
                self.verify(self.samples,*args)
        before = api['records'](self.before)
        after = api['records'](''.join(self.samples))
        for sample in before+after:
            sample['encoder'] = 1
        with self.assertRaises(ValueError):
            api['check'](before,after,0,12,True)
        self.assertTrue(api['check'](before,after,0,12)['main10_encode'])

    def test_retirement_is_separate_from_frame_delivery(self):
        def line(ms, dec=0, off=0, armed=0, a2h=1):
            return (f'us={ms*1000} enc=0 enc_rc=0 dec={dec} dec_rc=0 '
                    f'off_start={off-30000 if off else 0} off={off} off_rc=0 armed={armed} '
                    f'a2h={a2h} wd=0 storm=0 stage=23\n')

        origin = api['records'](self.before + line(200000))
        rows = api['records'](''.join(s + line(204000 + 2000*i, 203000000,
                                              204530000 if i else 0, int(not i), 50)
                                      for i, s in enumerate(self.samples)))
        verify = api['retirement']
        report = verify(origin, rows, 0, 12)
        self.assertEqual(report['idle_us'], 1500000)
        self.assertEqual(report['power_off_us'], 30000)
        self.assertEqual(report['interrupts'], 49)
        self.assertEqual(report['post_retire_ms'], 59470)
        with self.assertRaises(ValueError):
            verify(api['records'](self.before), rows, 0, 12)
        with self.assertRaises(ValueError):
            verify(origin, rows, 12, 12)
        with self.assertRaises(ValueError):
            verify(origin, rows[:-1], 0, 12)
        with self.assertRaises(ValueError):
            api['records'](self.before + line(200000)*2)
        for i, old, new in [
                (9, 'wd=0','wd=1'), (4,'off_rc=0','off_rc=-17'), (2,'storm=0','storm=1'),
                (7,'dec=203000000','dec=200000000'), (5,'a2h=50','a2h=2'), (1,'off=204530000','off=250000000'),
                (4,'dec_rc=0','dec_rc=0 wd=0'), (8,'enc_rc=0','enc_rc=unknown'), (30,'armed=0','armed=1'),
                (30,'off_start=204500000','off_start=252000000'), (0,'us=204000000','us=201000000')]:
            changed = [dict(row) for row in rows]
            self.assertIn(old, changed[i]['lifecycle'])
            changed[i]['lifecycle'] = changed[i]['lifecycle'].replace(old,new)
            with self.subTest(field=old), self.assertRaises(ValueError):
                verify(origin, changed, 0, 12)
        only = [dict(row, lifecycle=line(row['ms'], a2h=15).replace(' enc=0', ' enc=201000000')) for row in rows]
        self.assertIsNone(verify(origin, only, 12, 0)['power_off_us'])
        for row in rows:
            row['lifecycle'] = line(row['ms'], 203000000, a2h=50)
        with self.assertRaises(ValueError):
            verify(origin, rows, 0, 12)

    def test_hardware_main10_roundtrip(self):
        before = api['records'](self.before)
        after = api['records'](''.join(self.samples))
        for point in before + after:
            point['encoder'] = 1
        for point in after:
            point['enc-frames'] += 12
        r = dict(ok=True, frames_requested=12, encoded_frames=12, decoded_frames=12,
                 encoder_id='paravirtualized:com.unixnu.pianovideo.encoder.hevc',
                 hvcc_profile_idc=2, hvcc_bit_depth_luma=10, hvcc_bit_depth_chroma=10, pixel_format='x420',
                 hw_encoder_used=True, hw_decoder_used=True, hw_encoder_prop_ok=True, hw_decoder_prop_ok=True,
                 encode_errors=0, decode_errors=0, dropped_frames=0)
        result = dict(all_ok=True, mode='hevc-10bit-enc', hevc_10bit=r)
        for key, sample in [('vtpv_before', before[0]), ('vtpv_after', after[-1])]:
            result[key] = {'piano-video-vt-' + name: value for name, value in sample.items()}
        verify = api['main10_roundtrip']
        self.assertTrue(verify(before, after, 12, 12, result)['hardware_roundtrip'])
        validate = api['main10_result']
        with self.assertRaises(ValueError):
            validate(before, after, 12, 12, result, verify_x420=True)
        sampled = dict(r, verified_x420_frames=12, frames_with_low_luma_bits=10, async_finish=True, finish_status=0)
        self.assertEqual(validate(before, after, 12, 12, dict(result, hevc_10bit=sampled),
                                  verify_x420=True)['frames_with_low_luma_bits'], 10)
        for k, v in [('verified_x420_frames', 11), ('frames_with_low_luma_bits', 0), ('finish_status', -1)]:
            with self.subTest(field=k), self.assertRaises(ValueError):
                validate(before, after, 12, 12, dict(result, hevc_10bit={**sampled, k: v}), verify_x420=True)
        luma = dict(sampled, matching_luma_frames=12, sampled_luma_values=49152, mean_absolute_luma_error=.7)
        self.assertEqual(validate(before, after, 12, 12, dict(result, hevc_10bit=luma))['matching_frames'], 12)
        for k, v in [('matching_luma_frames', 11), ('sampled_luma_values', 0), ('mean_absolute_luma_error', float('nan'))]:
            with self.subTest(field=k), self.assertRaises(ValueError):
                validate(before, after, 12, 12, dict(result, hevc_10bit={**luma, k: v}))
        chroma = dict(luma, matching_chroma_frames=12, sampled_chroma_pairs=16128,
                      frames_with_low_cb_bits=12, frames_with_low_cr_bits=12,
                      mean_absolute_cb_error=.75, mean_absolute_cr_error=1.0)
        self.assertEqual(validate(before, after, 12, 12, dict(result, hevc_10bit=chroma))['sampled_chroma_pairs'], 16128)
        for k, v in [('matching_chroma_frames', 11), ('frames_with_low_cb_bits', 0), ('frames_with_low_cr_bits', True),
                     ('mean_absolute_cb_error', float('nan')), ('mean_absolute_cr_error', 1024),
                     ('sampled_chroma_pairs', 0)]:
            with self.subTest(field=k), self.assertRaises(ValueError):
                validate(before, after, 12, 12, dict(result, hevc_10bit={**chroma, k: v}))
        encode_trace = [{**point, 'dec-frames': 2} for point in after]
        only = dict(result, mode='main10-encode-only',
                    hevc_10bit=dict(r, decoded_frames=0, decode_skipped=True, hw_decoder_used=False),
                    vtpv_after={**result['vtpv_after'], 'piano-video-vt-dec-frames': 2})
        self.assertFalse(validate(before, encode_trace, 12, 0, only, encode_only=True)['hardware_roundtrip'])
        with self.assertRaises(ValueError):
            validate(before, after, 12, 0, only, encode_only=True)
        with self.assertRaises(ValueError):
            verify(before, encode_trace, 12, 0, only)
        for k, v in [('encoder_id', 'software'), ('hw_decoder_used', False), ('pixel_format', '420v'),
                     ('hvcc_bit_depth_chroma', 8), ('hvcc_profile_idc', 1), ('encoded_frames', 11),
                     ('dropped_frames', 1), ('hw_encoder_prop_ok', False)]:
            with self.subTest(field=k), self.assertRaises(ValueError):
                verify(before, after, 12, 12, dict(result, hevc_10bit={**r, k: v}))
        result['vtpv_after']['piano-video-vt-errors'] = 2
        with self.assertRaises(ValueError):
            verify(before, after, 12, 12, result)
        with self.assertRaises(ValueError):
            verify(before, after[:-1], 12, 12, result)


if __name__ == '__main__':
    unittest.main()
