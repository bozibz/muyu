# SPDX-License-Identifier: BSD-2-Clause-Patent
"""T05–T07 and P2A-16. 时序及硬件参数待对照 muyu 实时 FDT/厂商模块核实。"""
import unittest

if __package__:
    from .cross_subsystem_sleep_model import SleepReplay, ThermalVotes, Part
else:
    from cross_subsystem_sleep_model import SleepReplay, ThermalVotes, Part

verification_level = "host-only"


def setUpModule():
    print('T05-T07/P2A-16 verification_level = "host-only"')


class ThermalTest(unittest.TestCase):
    def test_T05_defaults_and_single_switch(self):
        base = ThermalVotes()
        self.assertEqual(list(base.flags.values()), [0] * 4)
        self.assertEqual(base.sample(0, ac=True, demand="High"), {})
        self.assertEqual(base.sample(1, emergency=True), {"cpu": "emergency-cap", "gpu": "ceiling"})
        self.assertNotIn("shutdown", base.sample(2, trip=True))
        for name, key in zip(base.switches, ("cpu", "bus", "rpmh", "shutdown")):
            with self.subTest(name=name):
                policy = ThermalVotes(name)
                self.assertEqual(sum(policy.flags.values()), 1)
                expected = {key} if key != "shutdown" else {"shutdown", "cpu", "gpu"}
                self.assertEqual(set(policy.sample(0, trip=key == "shutdown")), expected)

    def test_T06_park_and_holds(self):
        p = ThermalVotes("muyu-cpufreq", "muyu-bus-dcvs")
        self.assertEqual(p.sample(0, ac=True, demand="High"), {"cpu": "AC", "bus": "High"})
        self.assertEqual(p.sample(1499, ac=True, park=True), {"cpu": "Park", "bus": "High"})
        self.assertEqual(p.sample(1500, ac=True), {"cpu": "AC", "bus": "Mid"})
        self.assertEqual(p.sample(2999), {"cpu": "Battery", "bus": "Mid"})
        self.assertEqual(p.sample(3000)["bus"], "Low")
        p.sample(3100, demand="High")
        p.sample(3200, demand="Mid")
        self.assertEqual(p.sample(6100)["bus"], "Mid")
        self.assertEqual(p.sample(6200)["bus"], "Low")

    def test_T07_no_early_vote_release(self):
        for busy in ("gpu", "video", "both"):
            with self.subTest(busy=busy):
                s = SleepReplay()
                if busy != "video":
                    self.assertTrue(s.gpu.submit(0, 1))
                if busy != "gpu":
                    token = s.video.open(1)
                self.assertFalse(s.suspend())
                self.assertTrue(s.votes.drain_vote)
                self.assertEqual(s.pm.state, "Awake")
                self.assertNotIn(Part.DPU, s.pm.history)
                if busy != "video":
                    self.assertTrue(s.gpu.complete(0, 1, 90))
                if busy != "gpu":
                    self.assertIsNotNone(s.video.current(token))
                self.assertFalse(s.pm.ack(s.pm.epoch, Part.VIDEO, 91))


class JointSleepTest(unittest.TestCase):
    def test_P2A16_cycle(self):
        s = SleepReplay()
        old = s.usb.token
        self.assertTrue(s.suspend(freeze_ms=49, audio_ms=60, drain_ms=500))
        self.assertEqual(s.pm.state, "Sleeping")
        self.assertEqual(s.pm.history[-1], Part.UFS)
        self.assertFalse(s.votes.drain_vote)
        self.assertTrue(s.votes.frozen and s.sensors.frozen and s.usb.sleeping)
        self.assertFalse(s.panel.backlight or s.radio.en0 or s.radio.power_refs)
        self.assertEqual(s.votes.sample(501, emergency=True)["gpu"], "ceiling")
        self.assertTrue(s.wake(600))
        self.assertEqual((s.pm.state, s.pm.wake_reason), ("Awake", "power"))
        self.assertEqual(s.pm.restored, s.pm.history[::-1])
        self.assertEqual((s.usb.owner, s.usb.sdam_writes), ("Device", 0))
        self.assertNotEqual(s.usb.token, old)
        self.assertTrue(s.panel.backlight and s.radio.en0 and s.votes.drain_vote)
        self.assertFalse(s.sensors.frozen or s.votes.frozen)
        self.assertFalse(s.wake(700))

    def test_P2A16_deadlines_and_pending(self):
        for fault in (dict(freeze_ms=50), dict(audio_ms=61), dict(drain_ms=501),
                      dict(pending=True)):
            with self.subTest(fault=fault):
                s = SleepReplay()
                self.assertFalse(s.suspend(**fault))
                self.assertEqual(s.pm.state, "Awake")
                self.assertEqual(s.pm.restored, s.pm.history[::-1])
                self.assertTrue(s.panel.backlight and s.radio.en0 and s.votes.drain_vote)
                self.assertFalse(s.sensors.frozen or s.votes.frozen)
                self.assertEqual(s.usb.owner, "Device")

    def test_P2A16_usb_refusal(self):
        s = SleepReplay()
        self.assertFalse(s.suspend(usb_stopped=False))
        self.assertEqual((s.usb.state, s.usb.owner), ("Quarantined", "Device"))
        self.assertFalse(s.usb.request("Host"))
        self.assertTrue(s.votes.drain_vote and s.panel.backlight)

    def test_P2A16_stalled_frame(self):
        s = SleepReplay()
        self.assertTrue(s.suspend())
        self.assertTrue(s.wake(600, progress=False))
        self.assertEqual(s.pm.state, "Degraded")
        self.assertFalse(s.panel.backlight)
        self.assertTrue(s.sensors.frozen)
        self.assertIsNone(s.pm.begin(700))
