# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic AW88261 and ADSP tests. 硬件参数待对照 muyu 实时 FDT/厂商模块核实。"""

import unittest

from audio_protection_model import Audio, CHANNELS, IV

verification_level = "host-only"


def setUpModule():
    print('A01-A07/A11-A12 verification_level = "host-only"')


def healthy(now):
    return {ch: IV(.2, .4, now) for ch in CHANNELS}


class AudioTests(unittest.TestCase):
    def setUp(self):
        self.audio = Audio()
        self.token = self.audio.open("play")

    def finish(self, token, now):
        for part in (0, 1, 2, 3, "DMA", "GPR"):
            self.assertTrue(self.audio.ack(token, part, now))

    def test_A01_duplex_last_holder(self):
        for streams in (("play",), ("capture",), ("play", "capture"), ("capture", "play")):
            self.audio = Audio()
            for stream in streams:
                self.audio.open(stream)
            for stream in streams:
                self.assertTrue(self.audio.mapped)
                token = self.audio.stop(stream, 1)
            self.finish(token, 2)
            self.assertEqual(self.audio.releases, 1)
            self.assertFalse(self.audio.mapped)

    def test_A02_epoch(self):
        a = self.audio
        token = a.quiesce(0)
        self.assertFalse(a.ack(self.token, 0, 1))
        self.assertTrue(a.ack(token, 0, 2))
        self.assertFalse(a.ack(token, 0, 3))
        self.assertIsNone(a.open("play"))
        self.assertIsNone(a.quiesce(4))

    def test_A03_shared_deadline(self):
        for elapsed, expected in ((59, "Parked"), (60, "Parked"), (61, "Aborted")):
            self.audio = Audio()
            self.audio.open("play")
            self.finish(self.audio.quiesce(42), 42 + elapsed)
            self.assertEqual(self.audio.state, expected)

    def test_A04_mute_priority(self):
        a = self.audio
        self.assertTrue(a.backlight())
        token = a.quiesce(0)
        self.assertFalse(a.ack(token, 0, 10))
        a.end_backlight()
        self.assertFalse(a.backlight())
        self.assertFalse(a.ack(token, 0, 12, ok=False))
        self.assertTrue(a.mapped)
        self.finish(token, 13)
        self.assertEqual(a.state, "Aborted")

    def test_A05_keep_mapping(self):
        for first, last in (("DMA", "GPR"), ("GPR", "DMA")):
            a = Audio()
            a.open("capture")
            token = a.quiesce(1)
            for part in (0, 1, 2, 3, first):
                a.ack(token, part, 2)
            a.tick(62)
            self.assertTrue(a.mapped)
            self.assertFalse(a.wake(token))
            self.assertTrue(a.ack(token, last, 64))
            self.assertFalse(a.ack(token, last, 65))
            self.assertEqual((a.state, a.mapped, a.releases), ("Aborted", False, 1))

    def test_A06_iv_faults(self):
        for ch in CHANNELS:
            for fault in (IV(2, 0, 30), IV(0, -2, 30), IV(0, 0, 9),
                          IV(0, 0, 30, stuck=True), None):
                a = self.audio
                a.protect(self.token, healthy(30), 30, rearm=True)
                a.protect(self.token, {**healthy(30), ch: fault}, 30, isolated=True)
                self.assertEqual(a.muted, {ch})
                a.protect(self.token, healthy(31), 31)
                self.assertEqual(a.muted, CHANNELS)

    def test_A07_stop_wins(self):
        a = self.audio
        a.protect(self.token, healthy(1), 1)
        self.assertFalse(a.protect(self.token, {}, 2, isolated=True))
        self.assertEqual(a.muted, CHANNELS)
        token = a.quiesce(3)
        for key in (self.token, token):
            self.assertFalse(a.protect(key, healthy(4), 4, rearm=True))
            self.assertEqual(a.muted, CHANNELS)

    def test_A11_hal_and_micns(self):
        a = self.audio
        token = a.open("capture")
        a.protect(token, healthy(1), 1)
        self.assertEqual(a.render(token), (0,) * 4)
        self.assertTrue(a.enqueue(token, 1, 7))
        self.assertTrue(a.enqueue(token, 2, 8))
        self.assertFalse(a.enqueue(token, 3, 9))
        self.assertEqual(a.render(token), (0,) * 4)
        self.assertEqual(a.capture(token, 3), 3)
        self.assertEqual(a.capture(token, 3, mic_ns=True), 0)
        self.assertEqual(a.capture(token, 3, mic_ns=True, processed=1), 1)

    def test_A12_resume(self):
        a = self.audio
        self.assertTrue(a.enqueue(self.token, 90, 5))
        op = a.quiesce(91)
        self.finish(op, 92)
        self.assertTrue(a.wake(op))
        self.assertFalse(a.wake(op))
        new = a.open("play")
        a.protect(new, healthy(100), 100)
        self.assertFalse(a.enqueue(self.token, 101, 5))
        self.assertEqual(a.render(new), (0,) * 4)
        self.assertTrue(a.enqueue(new, 1, 8))
        self.assertFalse(a.enqueue(new, 1, 7))
        self.assertEqual(a.render(new), (8,) * 4)
