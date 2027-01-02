# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Boundary regressions for sleep, thermal, RTC, Wi-Fi and AW88261 models.

All cases are host-only. SM8635 hardware facts remain 待对照 muyu 实时 FDT/厂商模块核实.
"""
import unittest

try:
    from .sleep_model import Part, SleepModel
    from .thermal_rtc_pd_model import RtcModel, Sample, ThermalModel
    from .audio_protection_model import Audio, IV, CHANNELS
    from .wifi_awdl_model import TxRing
except ImportError:
    from sleep_model import Part, SleepModel
    from thermal_rtc_pd_model import RtcModel, Sample, ThermalModel
    from audio_protection_model import Audio, IV, CHANNELS
    from wifi_awdl_model import TxRing


class BoundaryTests(unittest.TestCase):
    def test_sleep_two_second_wake_is_suppressed(self):
        s = SleepModel()
        self.assertIsNone(s.begin(0, alarm=0))
        epoch = s.begin(0, alarm=3000)
        for part in Part:
            self.assertTrue(s.ack(epoch, part, 1))
        self.assertTrue(s.commit(epoch, 1))
        self.assertFalse(s.wake(epoch, 1999, "rtc"))
        self.assertTrue(s.wake(epoch, 3000, "rtc"))

    def test_thermal_single_bad_sensor_isolated(self):
        t = ThermalModel(("skin", "soc"))
        t.sample(0, {"skin": Sample(45), "soc": Sample(45)})
        t.sample(10, {"skin": Sample(45), "soc": Sample(45, valid=False)})
        self.assertEqual(t.status["skin"], "trusted")
        self.assertEqual(t.status["soc"], "estimated")
        self.assertFalse(t.tripped)

    def test_rtc_large_jump_requires_two_sources_and_budget(self):
        r = RtcModel()
        self.assertEqual(r.correct(1000, "rtc", 10_000_000, trusted=True), "confirm")
        self.assertEqual(r.correct(2000, "ntp", 10_000_000, trusted=True), "rebase")
        self.assertEqual(r.logs[-1]["applied"], 10_000_000)

    def test_wifi_tx_backpressure_and_stall(self):
        """验证队列背压和无进展超时。逐包时间戳过期待模型扩展。"""
        ring = TxRing(size=3, high=2, low=1, timeout_ms=50)
        self.assertEqual(ring.post(0), (0, 0))
        self.assertEqual(ring.post(1), (1, 1))
        self.assertIsNone(ring.post(2))
        self.assertTrue(ring.complete(3, 0))
        self.assertEqual(ring.post(4), (2, 2))
        self.assertFalse(ring.poll(52))
        self.assertTrue(ring.poll(53))
        self.assertIsNone(ring.post(53, control=True))

    def test_aw88261_iv_isolation(self):
        """验证 IV 故障通道隔离。校准摘要失配待模型扩展。"""
        a = Audio()
        token = a.open("play")
        healthy = {ch: IV(.2, .4, 10) for ch in CHANNELS}
        self.assertTrue(a.protect(token, healthy, 10, rearm=True))
        broken = dict(healthy)
        broken[1] = IV(2, 0, 10)
        self.assertFalse(a.protect(token, broken, 10, isolated=True))
        self.assertEqual(a.muted, {1})


if __name__ == "__main__":
    unittest.main()
