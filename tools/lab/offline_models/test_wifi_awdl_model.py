# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic W01–W12 and Boot 87/88. SM8635 待对照 muyu 实时 FDT/厂商模块核实。"""
import unittest
from dataclasses import replace

from wifi_awdl_model import Association, BssCache, Capabilities, Radio, TxRing, valid_vht

verification_level = "host-only"


def setUpModule():
    print('verification_level = "host-only"')


class WifiPolicyTests(unittest.TestCase):
    ready = Capabilities(True, True, True, True)

    def test_W01_wrap_and_control_reserve(self):
        ring = TxRing(4, 3, 1)
        for cycle in range(3):
            for slot in range(3):
                self.assertEqual(ring.post(cycle), (4 * cycle + slot, slot))
            self.assertIsNone(ring.post(cycle))
            self.assertEqual(ring.post(cycle, control=True), (4 * cycle + 3, 3))
            self.assertIsNone(ring.post(cycle, control=True))
            self.assertFalse(ring.complete(cycle, 4 * cycle - 4))
            for slot in range(4):
                self.assertTrue(ring.complete(cycle, 4 * cycle + slot))

    def test_W02_empty_software_queue_hardware_backpressure(self):
        ring = TxRing()
        software = list(range(7))
        while software:
            self.assertIsNotNone(ring.post(software.pop(0)))
        self.assertTrue(ring.paused)
        for ticket in range(3):
            ring.complete(7, ticket)
        self.assertTrue(ring.paused)
        self.assertEqual(ring.wakes, 0)
        for ticket in range(3, 7):
            ring.complete(8, ticket)
        self.assertFalse(ring.paused)
        self.assertEqual(ring.wakes, 1)

    def test_W03_stalled_completion(self):
        ring = TxRing(timeout_ms=20)
        ring.post(0)
        ring.post(19)
        self.assertFalse(ring.poll(19))
        self.assertTrue(ring.poll(20))
        self.assertTrue(ring.complete(21, 0))
        self.assertIsNone(ring.post(22, control=True))
        self.assertEqual(ring.wakes, 0)

    def test_W04_ttl_no_refresh(self):
        cache = BssCache(10)
        cache.scan(10, ["bss"])
        self.assertEqual(cache.read(19), ("bss",))
        self.assertEqual(cache.read(20), ())

    def test_W05_scan_invalidation(self):
        for entries, done in (([], True), (["partial"], False)):
            cache = BssCache(10)
            cache.scan(1, ["old"])
            cache.scan(2, entries, complete=done)
            self.assertFalse(cache.read(3))
        cache.scan(5, ["fresh"])
        cache.read(7)
        self.assertFalse(cache.read(6))
        self.assertFalse(cache.read(8))
        cache.scan(9, ["new"])
        self.assertFalse(cache.read(10, elapsed_known=False))
        self.assertFalse(cache.read(11))

    def test_W06_frequency_geometry(self):
        for width, center in ((20, 5180), (40, 5190), (80, 5210)):
            self.assertTrue(valid_vht(5180, center, width, 2, 8))
            self.assertFalse(valid_vht(5180, center + 5, width, 2, 8))
        self.assertTrue(valid_vht(5220, 5210, 80, 1, 8))
        self.assertFalse(valid_vht(5180, 5210, 40, 1, 8))

    def test_W07_vht20_restriction(self):
        for streams in (1, 2):
            self.assertFalse(valid_vht(5180, 5180, 20, streams, 9))
            self.assertTrue(valid_vht(5180, 5190, 40, streams, 9))

    def test_W08_freeze_deadline(self):
        for elapsed in (49, 50, 51):
            radio = Radio()
            token = radio.prepare_sleep(100)
            self.assertEqual(radio.freeze_ack(token, 100 + elapsed), elapsed == 49)
            self.assertEqual(radio.power_refs, 2)
            self.assertFalse(radio.stop_wifi(token, drained=False))
            self.assertEqual(radio.stop_wifi(token, drained=True), elapsed == 49)

    def test_W09_shared_uart_power(self):
        radio = Radio()
        token = radio.prepare_sleep(0)
        self.assertTrue(radio.freeze_ack(token, 1))
        self.assertTrue(radio.stop_wifi(token, drained=True))
        self.assertFalse(radio.stop_wifi(token, drained=True))
        self.assertEqual(radio.owners, {"bt_uart"})
        radio.close_uart()
        self.assertEqual(radio.power_refs, 0)

    def test_W10_rf_arbitration(self):
        radio = Radio(awdl_enabled=True)
        self.assertTrue(radio.acquire("bt_uart"))
        self.assertFalse(radio.acquire("wifi"))
        self.assertIsNone(radio.start_trial(self.ready))
        self.assertFalse(radio.release("wifi"))
        self.assertTrue(radio.release("bt_uart"))
        self.assertTrue(radio.acquire("wifi"))

    def test_W11_readonly_probe_and_en0(self):
        radio = Radio()
        self.assertTrue(self.ready.eligible())
        self.assertIsNone(radio.start_trial(self.ready))
        radio.awdl_enabled = True
        for field in ("firmware", "verified_identity", "cb_free", "concurrent"):
            caps = replace(self.ready, **{field: False})
            self.assertFalse(caps.eligible())
            self.assertIsNone(radio.start_trial(caps))
            token = radio.start_trial(self.ready)
            self.assertFalse(radio.finish_trial(token, caps))
            self.assertFalse(radio.awdl0)
            self.assertTrue(radio.en0)

    def test_W12_awdl_sleep_cancel(self):
        radio = Radio(awdl_enabled=True)
        first = radio.start_trial(self.ready)
        self.assertTrue(radio.finish_trial(first, self.ready))
        self.assertTrue(radio.awdl0 and radio.en0)
        radio.cancel_trial()
        second = radio.start_trial(self.ready)
        self.assertIsNotNone(second)
        radio.prepare_sleep(0)
        self.assertFalse(radio.finish_trial(second, self.ready))
        self.assertFalse(radio.awdl0)
        self.assertTrue(radio.en0)
        self.assertIsNone(radio.rf)

    def test_boot87_igtk_cleanup(self):
        self.assertFalse(Association().negotiate(pmf=False))
        for accepted in (True, False):
            session = Association()
            self.assertTrue(session.negotiate(pmf=True))
            self.assertEqual(session.install_igtk(accepted), accepted)
            self.assertEqual(session.igtk, accepted)
            session.fail()
            self.assertFalse(session.igtk)
            self.assertFalse(session.install_igtk(True))

    def test_boot88_sae_no_downgrade(self):
        for method in ("H&P", "H2E"):
            session = Association()
            self.assertTrue(session.negotiate(pmf=True, sae_required=True,
                                              akm="SAE", group=19, method=method))
            self.assertTrue(session.confirm_sae(True))
            self.assertTrue(session.install_igtk(True))
        for akm, group in (("PSK", 19), ("SAE", 20), ("SAE", 19)):
            session = Association()
            started = session.negotiate(pmf=True, sae_required=True, akm=akm,
                                        group=group, method="H2E")
            self.assertEqual(started, akm == "SAE" and group == 19)
            self.assertFalse(session.confirm_sae(False))
            self.assertFalse(session.negotiate(pmf=True, akm="PSK"))
            self.assertFalse(session.igtk)
