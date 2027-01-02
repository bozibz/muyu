# SPDX-License-Identifier: BSD-2-Clause-Patent
"""D01-D12 synthetic cases. 寄存器语义与真实 MM0 带宽授权待对照 muyu 实时 FDT/厂商模块核实。"""

import unittest

from dpu_slices_model import (
    Admission, Display, Panel, mapping_ok, split_cursor, ubwc_ok,
)

verification_level = "host-only"


def setUpModule():
    print('D01-D12 verification_level = "host-only"')


class DpuTests(unittest.TestCase):
    def setUp(self):
        self.d = Display()
        self.grant = Admission(True, 12, 12, True)

    def capture(self, mixers=3, dspp=3, right=(100, 200)):
        return self.d.capture(mixers, dspp, (100, 200), right)

    def switch(self, snap, admission):
        return self.d.switch(snap, 144, admission, shadow=(144, 144), latched=(True, True))

    def test_D01_no_write_without_targets(self):
        for mixers, dspp in [(0, 3), (3, 0), (3, 4), (1, 1)]:
            self.assertFalse(self.switch(self.capture(mixers, dspp), self.grant))
            self.assertFalse(self.d.color(self.capture(mixers, dspp), (1,), (1,)))
        self.assertEqual(self.d.writes, 0)

    def test_D02_ctl_stale_and_replay(self):
        old, fresh = self.capture(), self.capture()
        self.assertFalse(self.switch(old, self.grant))
        self.assertTrue(self.switch(fresh, self.grant))
        self.assertFalse(self.switch(fresh, self.grant))
        self.assertEqual(self.d.writes, 1)

    def test_D03_totals(self):
        for right in [(101, 200), (100, 201)]:
            self.assertFalse(self.switch(self.capture(right=right), self.grant))
        self.assertEqual(self.d.writes, 0)

    def test_D04_independent_admission(self):
        for permit in [Admission(False, 12, 12, True), Admission(True, 13, 12, True),
                       Admission(True, 12, 12)]:
            self.assertFalse(self.switch(self.capture(), permit))
        self.assertEqual(self.d.writes, 0)
        self.assertTrue(self.switch(self.capture(), self.grant))

    def test_D05_page_and_pa(self):
        self.assertTrue(mapping_ok(4096, 4096, 4096, 4096, 12288))
        self.assertFalse(mapping_ok(16384, 16384, 16384, 0, 65536))
        for pa in [0, -4096, 4097, 1 << 64, True]:
            self.assertFalse(mapping_ok(4096, pa, 4096, 0, 12288))
        self.assertFalse(mapping_ok(4096, 8192, 4096, 0, 12288, pa_limit=8192))

    def test_D06_guard_slot_and_overflow(self):
        for offset, size in [(8192, 4096), (4096, 8192), (12288, 4096),
                             (1, 4096), (0, 0), (0, 4097), (0, 1 << 64)]:
            self.assertFalse(mapping_ok(4096, 4096, size, offset, 12288))
        self.assertFalse(mapping_ok(4096, (1 << 64) - 4096, 8192, 0, 12288))

    def test_D07_rollback(self):
        for shadow, latched in [((144, 120), (True, True)), ((144, 144), (True, False))]:
            self.assertFalse(self.d.switch(self.capture(), 144, self.grant,
                                           shadow=shadow, latched=latched))
            self.assertEqual(self.d.rate, 120)
        self.assertEqual(self.d.rollbacks, 2)

    def test_D08_pcc_atomic(self):
        self.assertTrue(self.d.color(self.capture(), (1, 2), (1, 2)))
        self.assertFalse(self.d.color(self.capture(), (3, 4), (3, 5)))
        self.assertEqual(self.d.pcc, (1, 2))
        self.assertEqual(self.d.writes, 1)

    def test_D09_dcs_timeout(self):
        p = Panel()
        self.assertTrue(p.sleep())
        token = p.wake(1, 10)
        self.assertIsNone(p.wake(2, 10))
        p.poll(11)
        self.assertIsNone(p.wake(12, 10))
        self.assertFalse(p.complete(token + 1, 12, 10))
        self.assertTrue(p.complete(token, 13, 10))
        self.assertFalse(p.complete(token, 14, 10))
        self.assertFalse(p.frame(11))
        self.assertFalse(p.backlight)
        self.assertEqual((p.commands, p.finalized), (1, 1))

    def test_D10_cursor(self):
        self.assertEqual(split_cursor(90, 24, 100), ((0, 90, 0, 10), (1, 0, 10, 14)))
        self.assertEqual(split_cursor(100, 8, 100), ((1, 0, 0, 8),))
        self.assertFalse(split_cursor(199, 2, 100))

    def test_D11_ubwc(self):
        self.assertTrue(ubwc_ok((0, 64), (64, 256), 320))
        for meta in [(319, 2), (-1, 64), (0, 65), (0, 1 << 64)]:
            self.assertFalse(ubwc_ok(meta, (64, 256), 320))

    def test_D12_first_frame_and_stall(self):
        p = Panel()
        self.assertTrue(p.sleep())
        token = p.wake(5, 10)
        self.assertFalse(p.frame(1))
        self.assertTrue(p.complete(token, 14, 1))
        self.assertFalse(p.backlight)
        self.assertFalse(p.sleep())
        self.assertTrue(p.frame(2))
        self.assertTrue(p.backlight)
        self.assertFalse(p.frame(2))
        self.assertFalse(p.sleep())
