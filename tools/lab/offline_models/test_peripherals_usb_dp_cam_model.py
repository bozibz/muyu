# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic E01-E13. SM8635 lane, privacy and transfer behavior 待对照 muyu 实时 FDT/厂商模块核实。"""
import unittest

from peripherals_usb_dp_cam_model import Camera, Display, Gadget, RAM, Usb

verification_level = "host-only"


def setUpModule():
    print('E01-E13 verification_level = "host-only"')


def connect(dp, epoch=0, **changes):
    block = bytearray(128)
    block[1:7] = bytes([255] * 6)
    block[-1] = -sum(block) % 256
    args = dict(alt=True, orientation="normal", usb3_busy=False, aux_ms=10, edid=bytes(block),
                mixers=1, bandwidth=True, used=RAM-4096, extra=4096, train=lambda n: True,
                first_frame=True)
    return dp.connect(epoch, **(args | changes))


class Peripherals(unittest.TestCase):
    def test_E01_fake(self):
        self.assertFalse(connect(Display()))
        with self.assertRaises(ValueError):
            Display(fake=True, real=True)
        dp = Display(fake=True)
        self.assertFalse(connect(dp))
        self.assertFalse(dp.simulate(0, 10, 1))
        self.assertFalse(dp.simulate(10, 10, -1))
        self.assertTrue(dp.simulate(10, 10, 1))

    def test_E02_lanes(self):
        dp = Display(real=True)
        for bad in (dict(alt=False), dict(orientation="unknown"), dict(usb3_busy=True)):
            self.assertFalse(connect(dp, **bad))
            self.assertIsNone(dp.lanes)
        self.assertTrue(connect(dp, orientation="reverse"))
        self.assertFalse(connect(dp))

    def test_E03_bounded(self):
        for bad in (dict(edid=b""), dict(edid=bytes(128)), dict(aux_ms=51),
                    dict(first_frame=False), dict(train=lambda n: False)):
            dp = Display(real=True)
            self.assertFalse(connect(dp, **bad))
            self.assertIsNone(dp.lanes)
            self.assertTrue(dp.primary)
        self.assertEqual(dp.attempts, 3)
        self.assertFalse(connect(dp, dp.epoch, train=lambda n: dp.disconnect(dp.epoch, fence_done=True)))
        self.assertFalse(dp.online)

    def test_E04_admission(self):
        for bad in (dict(mixers=0), dict(bandwidth=False), dict(extra=4097), dict(used=-1)):
            dp = Display(real=True)
            self.assertFalse(connect(dp, **bad))
            self.assertEqual(dp.attempts, 0)

    def test_E05_fence(self):
        dp = Display(real=True)
        self.assertTrue(connect(dp))
        lease = dp.lanes
        self.assertFalse(dp.disconnect(0, fence_done=False))
        self.assertFalse(connect(dp, 1))
        self.assertFalse(dp.retire((1, "normal")))
        self.assertTrue(dp.retire(lease))
        self.assertFalse(connect(dp, 0))
        self.assertTrue(connect(dp, 1))
        self.assertFalse(dp.disconnect(0, fence_done=True))
        self.assertTrue(dp.online)

    def test_E06_consent(self):
        cam = Camera()
        for missing in ("consent", "indicator", "unlocked", "awake"):
            args = dict(consent=True, indicator=True, unlocked=True, awake=True)
            args[missing] = False
            self.assertFalse(cam.start(**args))
            self.assertIsNone(cam.submit(1, 1, 1, 1))
        self.assertFalse(cam.indicator)

    def camera(self):
        cam = Camera()
        self.assertTrue(cam.start(consent=True, indicator=True, unlocked=True, awake=True))
        return cam

    def test_E07_frames(self):
        cam = self.camera()
        self.assertIsNone(cam.submit(5, 4, 4, 16))
        self.assertIsNone(cam.submit(4, 4, 4, 15))
        a, b, c = [cam.submit(4, 4, 4, 16) for _ in range(3)]
        self.assertIsNone(c)
        self.assertEqual(cam.dropped, 1)
        self.assertFalse(cam.complete(a, 17))
        self.assertFalse(cam.complete(b, 16, "unknown"))
        t = cam.submit(4, 4, 4, 16)
        self.assertTrue(cam.complete(t, 16))
        self.assertFalse(cam.complete(t, 16))
        self.assertEqual(cam.delivered, 1)

    def test_E08_privacy(self):
        for reason in ("revoke", "lock", "sleep"):
            cam = self.camera()
            ticket = cam.submit(4, 4, 4, 16)
            self.assertFalse(cam.stop(reason))
            self.assertFalse(cam.stop("sleep"))
            self.assertTrue(cam.indicator)
            self.assertFalse(cam.complete(ticket, 16))
            self.assertFalse(cam.indicator)
            self.assertEqual(cam.delivered, 0)

    def test_E09_acm(self):
        for g in (Gadget(endpoints=True), Gadget(ncm=True)):
            self.assertEqual(g.functions, ("ACM",))
            self.assertFalse(g.set_alt(1))

    def test_E10_ntb(self):
        g = Gadget(ncm=True, endpoints=True)
        self.assertTrue(g.set_alt(1))
        for args in [(32, 31, 12, 8), (32, 32, 11, 8), (32, 32, 12, 21)]:
            self.assertFalse(g.submit_ntb(*args))
        self.assertEqual([g.submit_ntb(32, 32, 12, 20) for _ in range(3)], [True, True, False])
        self.assertTrue(g.complete())
        self.assertTrue(g.set_alt(0))
        self.assertFalse(g.submit_ntb(32, 32, 12, 20))
        self.assertTrue(g.set_alt(1))
        self.assertEqual(g.pending, 0)

    def draining(self):
        u = Usb()
        self.assertTrue(u.snapshot("Device"))
        self.assertTrue(u.grant(u.token))
        self.assertTrue(u.request("Host"))
        return u

    def test_E11_exclusive(self):
        u = self.draining()
        t = u.token
        self.assertFalse(u.halt(t, irq=True, dma=False, halted=True))
        self.assertFalse(u.grant(t))
        self.assertEqual(u.owner, "Device")
        self.assertTrue(u.halt(t, irq=True, dma=True, halted=True))
        self.assertIsNone(u.owner)
        self.assertFalse(u.dr_swap(t, ack=True, observed="Device"))
        self.assertFalse(u.grant(t))
        self.assertTrue(u.dr_swap(t, ack=True, observed="Host"))
        self.assertTrue(u.grant(t))
        self.assertFalse(u.grant(t))
        self.assertEqual(u.owner, "Host")
        self.assertNotEqual(t, u.token)

    def test_E12_stale(self):
        for event in ("detach", "glink", "sleep"):
            u = self.draining()
            t = u.token
            self.assertTrue(u.halt(t, irq=True, dma=True, halted=True))
            self.assertTrue(u.invalidate(event, stopped=True))
            self.assertNotEqual(t, u.token)
            self.assertFalse(u.dr_swap(t, ack=True, observed="Host"))
            self.assertEqual(u.snapshot("Device"), event != "sleep")
            self.assertFalse(u.grant(t))
        u = self.draining()
        self.assertFalse(u.invalidate("sleep", stopped=False))
        self.assertFalse(u.snapshot("Host"))
        self.assertEqual(u.owner, "Device")

    def test_E13_log(self):
        for host in (False, True):
            for device in (False, True):
                for role, enabled in (("Device", device), ("Host", host)):
                    u = Usb(host=host, device=device)
                    self.assertEqual(u.snapshot(role), enabled)
                    self.assertEqual(u.grant(u.token), enabled)
                    self.assertTrue(u.invalidate("detach", stopped=True))
                    self.assertTrue(u.ram_log)
                    self.assertEqual(u.sdam_writes, 0)
