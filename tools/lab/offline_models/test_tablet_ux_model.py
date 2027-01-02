# SPDX-License-Identifier: BSD-2-Clause-Patent
"""U01–U16, host-only. SM8635 input and SSC assumptions 待对照 muyu 实时 FDT/厂商模块核实。"""
import unittest
from tablet_ux_model import Calibration, Capability, Cover, KeyboardSession, Sensors, Startup

verification_level = "host-only"


def setUpModule():
    print(f'U01-U16 verification_level = "{verification_level}"')


class TabletTests(unittest.TestCase):
    def setUp(self):
        self.cover = Cover()
        self.osk = KeyboardSession(self.cover)
        self.sensors = Sensors()
        self.boot = Startup()

    def attach(self, pad=True):
        self.cover.attach(bound=True, authenticated=True, keyboard=True, pad=pad, lid=True)

    def test_U01_identity(self):
        for bound, auth in ((False, False), (True, False), (False, True)):
            self.cover.attach(bound=bound, authenticated=auth, keyboard=True)
            self.assertEqual(self.cover.keyboard.state, "Unavailable")
            self.cover.detach()

    def test_U02_pad_isolation(self):
        self.attach(pad=False)
        self.assertEqual(self.cover.pad.state, "Unavailable")
        self.assertTrue(self.cover.report(self.cover.keyboard.token, values=[1]))
        self.assertEqual(self.cover.keys, {1})

    def test_U03_hotplug_and_rollback(self):
        self.attach()
        old = self.cover.keyboard.token
        self.cover.report(old, values=[1])
        self.cover.report(self.cover.pad.token, pad=True, values=[2])
        self.assertTrue(self.cover.keys and self.cover.contacts)
        self.cover.detach(sleep=True)
        self.assertFalse(self.cover.keys or self.cover.contacts)
        self.attach()
        self.assertFalse(self.cover.report(old, values=[2]))
        self.assertTrue(all(a < b for a, b in zip(old, self.cover.keyboard.token)))
        c = Capability()
        token = c.begin()
        self.assertEqual(c.state, "Probing")
        self.assertTrue(c.probe_result(token, True))
        self.assertEqual(c.state, "Ready")
        c.activate(token)
        c.degrade(token)
        self.assertEqual(c.state, "Degraded")
        c.quiesce()
        self.assertEqual(c.state, "Quiescing")
        self.assertFalse(c.rollback(drained=False))
        self.assertEqual(c.state, "Quarantined")
        with self.assertRaises(RuntimeError):
            c.begin()
        self.assertTrue(c.finish(token, True))
        self.assertEqual(c.state, "Disabled")

    def test_U04_lid(self):
        self.attach()
        token = self.cover.lid.token
        for stable, hall, policy in ((False, True, True), (True, False, True), (True, True, False)):
            self.cover.lid_event(token, True, stable=stable, hall_verified=hall, policy_allowed=policy)
        self.assertEqual(self.cover.sleep_requests, 0)
        for _ in range(2):
            self.cover.lid_event(token, True, stable=True, hall_verified=True, policy_allowed=True)
        self.assertEqual(self.cover.sleep_requests, 1)

    def test_U05_dual_keyboard(self):
        for cover_first in (False, True):
            self.attach()
            self.osk.device("bt", kind="bt-keyboard", connected=True, usable=True)
            self.assertTrue(self.osk.visible(recall=True))
            for drop_cover in (cover_first, not cover_first):
                self.assertFalse(self.osk.visible())
                if drop_cover:
                    self.cover.detach()
                else:
                    self.osk.device("bt", kind="bt-keyboard", connected=False, usable=False)
            self.assertTrue(self.osk.visible())

    def test_U06_no_phantom_keyboard(self):
        for kind in ("virtual", "pad", "buttons", "bt-keyboard"):
            self.osk.device(kind, kind=kind, connected=kind != "bt-keyboard", usable=True)
        self.assertTrue(self.osk.visible())
        self.assertFalse(self.osk.visible(focus=False))

    def test_U07_lock(self):
        self.assertTrue(self.osk.inject(1))
        self.osk.lock()
        self.assertFalse(self.osk.inject(2))
        self.assertEqual(self.osk.queue, [])
        self.assertFalse(self.osk.visible(recall=True))
        self.assertTrue(self.osk.visible(secure=True))

    def test_U08_ram_session(self):
        self.osk.inject(1)
        self.osk.words.add("sample")
        self.osk.end()
        self.assertFalse(self.osk.words or self.osk.queue or self.osk.inject(2))
        fresh = KeyboardSession(self.cover)
        self.assertFalse(fresh.words or fresh.queue)

    def sample(self, name, value, epoch=0):
        return self.sensors.sample(name, Calibration("ssc", 1, Sensors.units[name]),
                                   value, age_ms=0, epoch=epoch)

    def test_U09_calibration(self):
        for cal in (None, Calibration("ssc", 1, "degrees"), Calibration("ssc", 1, "lux", False),
                    Calibration("unknown", 1, "lux"), Calibration("ssc", 2, "lux")):
            self.assertFalse(self.sensors.sample("light", cal, 42, age_ms=0, epoch=0))
        self.assertFalse(self.sensors.sample("light", Calibration("ssc", 1, "lux"),
                                             42, age_ms=1000, epoch=0))

    def test_U10_channel_isolation(self):
        self.sample("orientation", 90)
        self.sample("light", 70)
        self.assertFalse(self.sample("light", None))
        self.assertEqual(self.sensors.values, {"orientation": 90})

    def test_U11_atomic_rotation(self):
        self.sample("orientation", 90)
        for stable, locked, touch in ((False, False, True), (True, True, True), (True, False, False)):
            self.assertFalse(self.sensors.rotate(stable=stable, locked=locked, display_ok=True, touch_ok=touch))
            self.assertEqual((self.sensors.display, self.sensors.touch), (0, 0))
        self.assertTrue(self.sensors.rotate(stable=True, locked=False, display_ok=True, touch_ok=True))
        self.assertEqual((self.sensors.display, self.sensors.touch), (90, 90))

    def test_U12_brightness(self):
        for lux, expected in ((1000, 55), (0, 50)):
            self.sample("light", lux)
            self.assertEqual(self.sensors.brightness(100), expected)
        self.sensors.manual = 80
        self.assertEqual(self.sensors.brightness(100), 80)
        self.assertEqual(self.sensors.brightness(60), 60)
        self.sensors.sleep()
        self.assertFalse(self.sample("light", 10, 1))
        self.sensors.first_frame()
        self.assertFalse(self.sample("light", 10, 0))
        self.assertTrue(self.sample("light", 10, 1))
        self.sensors.manual = None
        self.assertEqual(self.sensors.brightness(100), 45)

    def test_U13_diagnostic_receiver(self):
        self.boot.update(requested=True, receiver=False, rollback=True)
        self.assertFalse(self.boot.quiet)

    def test_U14_restore_visibility(self):
        for fault in ("timeout", "error"):
            self.boot.update(requested=True, receiver=True, rollback=True)
            self.assertTrue(self.boot.quiet)
            self.boot.update(requested=True, receiver=True, rollback=True, fault=fault)
            self.assertFalse(self.boot.quiet)
            self.assertEqual(self.boot.reason, fault)

    def test_U15_btm_dependencies(self):
        items = dict(a="optional", b="unknown", c="critical", d="optional", e="optional")
        original = items.copy()
        self.assertEqual(self.boot.audit(items, {"c": ["d"], "d": ["e"], "e": ["c"]}), ("a",))
        self.assertEqual(items, original)

    def test_U16_session_end(self):
        self.boot.audit({"extra": "optional"}, {})
        self.boot.update(requested=True, receiver=True, rollback=True)
        self.boot.end()
        self.assertFalse(self.boot.preview or self.boot.quiet)
        self.assertEqual(self.boot.persistent_writes, 0)
