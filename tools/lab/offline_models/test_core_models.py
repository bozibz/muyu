# SPDX-License-Identifier: BSD-2-Clause-Patent
"""host-only synthetic tests. Timing and hardware assumptions 待对照 muyu 实时 FDT/厂商模块核实。"""
import unittest

if __package__:
    from .sleep_model import Part, SleepModel
    from .thermal_rtc_pd_model import PdModel, RtcModel, Sample, ThermalModel
else:
    from sleep_model import Part, SleepModel
    from thermal_rtc_pd_model import PdModel, RtcModel, Sample, ThermalModel


def setUpModule():
    print("verification_level=host-only")


class SleepTest(unittest.TestCase):
    def setUp(self):
        self.s = SleepModel(uart_refs=2)
        self.e = self.s.begin(0, alarm=3000)

    def ready(self):
        for part in Part:
            self.assertTrue(self.s.ack(self.e, part, 10))
        self.assertEqual(self.s.completed_mask, self.s.required_mask)

    def test_S01_one_shot(self):
        self.ready()
        self.assertTrue(self.s.commit(self.e, 500))
        self.assertFalse(self.s.commit(self.e, 500))
        self.assertTrue(self.s.wake(self.e, 501, "power"))
        self.assertFalse(self.s.wake(self.e, 502, "rtc"))
        self.assertEqual(self.s.wake_reason, "power")

    def test_S02_reverse_rollback(self):
        for part in (Part.TOUCH, Part.BT, Part.AUDIO):
            self.s.ack(self.e, part, 1)
        self.s.ack(self.e, Part.USB, 2, ok=False)
        self.assertEqual(self.s.restored, [Part.AUDIO, Part.BT, Part.TOUCH])
        self.assertEqual(self.s.state, "Awake")

    def test_S03_stale_epoch(self):
        self.s.abort(self.e)
        newer = self.s.begin(10)
        self.assertFalse(self.s.ack(self.e, Part.AUDIO, 600))
        self.assertTrue(self.s.ack(newer, Part.AUDIO, 15))
        self.assertFalse(self.s.ack(newer, Part.AUDIO, 16))

    def test_S04_wifi_split(self):
        self.assertFalse(self.s.ack(self.e, Part.WIFI_STOP, 1))
        self.assertTrue(self.s.ack(self.e, Part.WIFI_FREEZE, 49))
        self.assertFalse(self.s.commit(self.e, 50))
        self.assertTrue(self.s.ack(self.e, Part.AUDIO, 60))
        self.assertTrue(self.s.ack(self.e, Part.WIFI_STOP, 200))

    def test_S05_freeze_boundary(self):
        self.assertFalse(self.s.ack(self.e, Part.WIFI_FREEZE, 50))
        self.assertEqual(self.s.state, "Awake")

    def test_S06_shared_deadline(self):
        self.s.ack(self.e, Part.WIFI_FREEZE, 49)
        self.assertFalse(self.s.ack(self.e, Part.AUDIO, 61))
        self.e = self.s.begin(100)
        for part in Part:
            self.s.ack(self.e, part, 101)
        self.assertFalse(self.s.commit(self.e, 601))
        self.assertEqual(self.s.state, "Awake")

    def test_S07_uart_ref(self):
        self.s.ack(self.e, Part.BT, 2)
        self.s.ack(self.e, Part.BT, 3)
        self.assertEqual(self.s.uart_refs, 1)
        self.s.abort(self.e)
        self.assertEqual(self.s.uart_refs, 2)

    def test_S08_alarm_and_hall(self):
        self.ready()
        self.s.commit(self.e, 20)
        self.assertFalse(self.s.wake(self.e, 2020, "rtc"))
        self.assertFalse(self.s.wake(self.e, 2020, "hall"))
        self.assertTrue(self.s.wake(self.e, 3000, "rtc"))
        self.assertIsNone(self.s.begin(3000, alarm=3000))

    def test_S09_pending_and_dependencies(self):
        self.assertFalse(self.s.ack(self.e, Part.UFS, 1))
        self.assertFalse(self.s.ack(self.e, Part.DPU, 1))
        self.ready()
        self.assertFalse(self.s.commit(self.e, 20, pending=True))
        self.assertEqual(self.s.state, "Awake")

    def test_S10_degraded_blocks_sleep(self):
        self.ready()
        self.s.commit(self.e, 20)
        self.s.wake(self.e, 100, "power", first_frame=False)
        self.assertEqual(self.s.state, "Degraded")
        self.assertIsNone(self.s.begin(101))


class PolicyTest(unittest.TestCase):
    def test_T01_isolation(self):
        t = ThermalModel(range(5))
        t.sample(0, {0: Sample(float("nan")), 1: Sample(float("inf")),
                     2: Sample(120, valid=False), 3: Sample(110)})
        self.assertEqual(list(t.status.values()),
                         ["offline", "offline", "estimated", "trusted", "offline"])
        self.assertEqual(t.hot_since, {3: 0})

    def test_T02_stuck_and_hot(self):
        t = ThermalModel(range(3))
        for now in range(0, 1001, 250):
            trip = t.sample(now, {0: Sample(130, fresh=False), 1: Sample(0, fresh=False),
                                  2: Sample(107)})
            self.assertEqual(trip, now == 1000)
        self.assertEqual(t.hot_since, {2: 0})

    def test_T03_gap_and_source(self):
        t = ThermalModel(range(2))
        for i in range(7):
            self.assertFalse(t.sample(i*250, {i % 2: Sample(110)}))
        for now in (1751, 2001, 2251, 2501, 2750):
            self.assertFalse(t.sample(now, {0: Sample(110)}))
        self.assertTrue(t.sample(2751, {0: Sample(110)}))

    def test_T04_dropout_and_reset(self):
        t = ThermalModel([0])
        trips = [t.sample(i*200, {0: Sample(110)}) for i in range(10)]
        self.assertEqual(sum(trips), 1)
        t.sample(2000, {})
        self.assertTrue(t.all_offline and t.degraded and t.tripped)
        for now in (2100, 2200, 2300):
            t.sample(now, {0: Sample(50)})
            self.assertEqual(t.degraded, now < 2300)
        self.assertFalse(t.tripped)

    def test_T08_slew_jump_zero_write(self):
        r = RtcModel()
        r.correct(1000, "placeholder", 3000, trusted=True)
        self.assertEqual(r.offset_us, 0)
        r.correct(2000, "a", 2_000_000, trusted=True)
        self.assertEqual(r.offset_us, 500)
        r.correct(3000, "a", -1_000_000, trusted=True)
        self.assertEqual(r.offset_us, 0)
        for n, source in enumerate(("a", "a", "b")):
            r.correct(4000+n, source, -3_000_000, trusted=True)
        self.assertEqual([event["reason"] for event in r.logs[-3:]], ["confirm", "confirm", "rebase"])
        self.assertEqual((r.epoch, r.mono_ms, r.sdam_writes), (1, 4002, 0))
        with self.assertRaises(ValueError):
            r.correct(1, "a", 0)

    def test_T09_ttl_alarm_retry(self):
        r = RtcModel()
        r.correct(100, "a", 100, trusted=True)
        self.assertFalse(r.can_arm(0, 100))
        self.assertFalse(r.can_arm(1, 101))
        self.assertFalse(r.can_arm(0, 101, pending=True))
        self.assertTrue(r.can_arm(0, 101))
        self.assertFalse(r.fresh(0, 100))
        self.assertFalse(r.fresh(99, 100, elapsed_known=False))
        self.assertEqual(sum(r.request_sync() for _ in range(100)), 1)

    def test_T10_charge_hysteresis(self):
        p = PdModel()
        e = p.reset(connected=True)
        self.assertEqual([p.charge(e, n) for n in (79, 80, 79, -1, 76, 75)],
                         [False, True, True, None, True, False])

    def test_T11_swap_and_voltage(self):
        p = PdModel()
        for accepted, role, voltage, pdo in ((False, True, 9000, True), (True, False, 9000, True),
                                             (True, True, 5000, True), (True, True, 9000, False),
                                             (True, True, 9000, True)):
            e = p.reset(connected=True)
            p.swap(e)
            p.reply(e, "Swap", accepted=accepted, role_confirmed=role)
            p.reply(e, "VDM", accepted=True, millivolts=voltage, pdo=pdo)
            self.assertEqual(p.state == "Stable", accepted and role and voltage == 9000 and pdo)

    def test_T12_service_restart(self):
        for step in ("Swap", "VDM"):
            p = PdModel()
            e = p.reset(connected=True)
            p.swap(e)
            if step == "VDM":
                p.reply(e, "Swap", accepted=True, role_confirmed=True)
            p.reset()
            new = p.reset(connected=True)
            p.swap(new)
            if step == "VDM":
                p.reply(new, "Swap", accepted=True, role_confirmed=True)
            self.assertFalse(p.reply(e, step, accepted=True, role_confirmed=True, millivolts=9000, pdo=True))
            self.assertEqual(p.state, step)
            self.assertIsNone(p.charge(e, 80))
