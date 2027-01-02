# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic tests for V3 and Metal. SM8635 hardware 待对照 muyu 实时 FDT/厂商模块核实。"""
from hashlib import sha256
import unittest

import video_metal_budget_model as vm

verification_level = "host-only"
PROOFS = dict(drained=True, stopped=True, unmapped=True, returned=True)


def setUpModule():
    print(f'Video/Metal verification_level = "{verification_level}"')


class VideoTests(unittest.TestCase):
    def test_V01_four_slots_encoder(self):
        core = vm.VideoCore()
        sessions = [core.open(i) for i in range(4)]
        self.assertNotIn(None, sessions)
        self.assertIsNone(core.open(4))
        self.assertFalse(core.acquire_encoder())
        for token in sessions:
            self.assertTrue(core.close(token, **PROOFS))
        self.assertTrue(core.acquire_encoder())
        self.assertIsNone(core.open(1))

    def test_V02_cost_and_idle(self):
        core = vm.VideoCore((10, 8192, 8192))
        token = core.open(1)
        for field, value in (("pixels", 10), ("wired", 4097), ("arena", 4097)):
            self.assertIsNone(core.open(2, **{field: value}))
        self.assertFalse(core.evictable(token, 501))
        core.activity(token, 5, drained=True)
        self.assertEqual([core.evictable(token, 5 + n) for n in (499, 500, 501)],
                         [False, True, True])

    def test_V03_sid_generation(self):
        core = vm.VideoCore()
        old = core.open(1)
        core.close(old, **PROOFS)
        core.serial = 65535
        new = core.open(1)
        self.assertEqual(old[0], new[0])
        self.assertFalse(core.activity(old, 0, drained=True))
        self.assertFalse(core.close(old, **PROOFS))
        self.assertIsNotNone(core.current(new))
        core.serial = (2 << 16) - 1  # One tick before the second 16-bit SID wrap.
        self.assertNotEqual(core.open(2)[0], new[0])

    def test_V04_p010(self):
        valid = [64, 32, 10, 128, 128, 4096, 6144]
        self.assertTrue(vm.p010_valid(*valid))
        for i, value in ((0, 63), (2, 8), (3, 126), (4, 127), (5, 4094), (6, 6142)):
            values = valid.copy()
            values[i] = value
            self.assertFalse(vm.p010_valid(*values))
        self.assertFalse(vm.p010_valid(64, 32, 10, 128, 2**63, 4096, 2**64 - 2))

    def test_V05_vp9(self):
        self.assertFalse(vm.vp9_valid(0, 8))
        for profile in (0, 1, 2):
            for depth in (8, 10):
                self.assertEqual(vm.vp9_valid(profile, depth, enabled=True),
                                 (profile, depth) in ((0, 8), (2, 10)))

    def test_V06_surface_reopen(self):
        core = vm.VideoCore()
        token = core.open(42)
        self.assertIsNone(core.open(42))
        session = core.current(token)
        self.assertTrue(core.close(token, **PROOFS))
        self.assertEqual(session.history, ["Running", "Closing", "Drain", "DMAStopped",
                                           "Unmap", "Released"])
        self.assertFalse(core.close(token, **PROOFS))
        self.assertTrue(core.can_sleep())
        self.assertIsNotNone(core.open(42))

    def test_V07_quarantine(self):
        for missing in PROOFS:
            with self.subTest(missing=missing):
                core = vm.VideoCore()
                token = core.open(42)
                self.assertFalse(core.close(token, **{**PROOFS, missing: False}))
                held = core.sessions[token[0]]
                self.assertEqual((held.phase, held.surface), ("Quarantined", 42))
                self.assertIsNone(core.open(43))
                self.assertFalse(core.close(token, **PROOFS))
                self.assertFalse(core.can_sleep())

    def test_V08_physical_budget(self):
        self.assertEqual(vm.PageBudget().capacity, 12 * 1024**3)
        self.assertEqual(vm.COMPRESSION_LIMIT, 5 * 1024**3 // 2)
        budget = vm.PageBudget(3 * vm.PAGE)
        for owner in ("GPU", "Video", "DPU"):
            self.assertTrue(budget.retain("surface", owner, [1, 2]))
        self.assertFalse(budget.retain("surface", "GPU", [1, 3]))
        self.assertTrue(budget.retain("alias", "GPU", [2, 3]))
        self.assertFalse(budget.retain("extra", "GPU", [4]))
        self.assertEqual(budget.used, 3 * vm.PAGE)
        for owner in ("GPU", "Video"):
            budget.release("surface", owner)
        self.assertEqual(budget.used, 3 * vm.PAGE)
        budget.release("surface", "DPU")
        self.assertEqual(budget.used, 2 * vm.PAGE)
        budget.release("alias", "GPU")
        self.assertEqual(budget.used, 0)

    def test_V09_readonly_chain(self):
        self.assertTrue(vm.verify_native_metal())
        names = [f"{i:04d}-mock.patch" for i in range(1, 8)]
        paths = [vm.PREFIX + n for n in names]
        files = {p: p.encode() for p in paths}
        files[vm.PREFIX + "series"] = "\n".join(names).encode()
        hashes = {p: sha256(data).hexdigest() for p, data in files.items()}
        lock = {"nativemetal": {"patches": paths}, "local_sha256": hashes}
        self.assertTrue(vm.validate_chain(lock, files))
        self.assertFalse(vm.validate_chain(lock, {k: v for k, v in files.items() if k != paths[0]}))
        self.assertFalse(vm.validate_chain(lock, {**files, vm.PREFIX + "0008-x.patch": b"x"}))
        self.assertFalse(vm.validate_chain(lock, {**files, paths[0]: b"changed"}))
        self.assertFalse(vm.validate_chain({**lock, "nativemetal": {"patches": paths[::-1]}}, files))
        hashes.pop(paths[1])
        self.assertFalse(vm.validate_chain(lock, files))

    def test_V10_rebuild(self):
        cache = vm.ShaderCache()
        for length, sync in ((2, True), (3, False)):
            self.assertFalse(cache.store(b"abc", length, sync_requested=True, sync_ok=sync))
            self.assertEqual(cache.load(lambda: b"rebuilt"), b"rebuilt")
        self.assertTrue(cache.store(b"abc", 3))
        self.assertEqual(cache.load(self.fail), b"abc")
        cache.entry = (b"bad", cache.entry[1])
        self.assertEqual(cache.load(lambda: b"rebuilt"), b"rebuilt")

    def test_V11_nonblocking_trim(self):
        bo = vm.BufferObject()
        self.assertEqual([bo.notify_oom(n) for n in (0, 249, 250)], [True, False, True])
        self.assertEqual([bo.reclaimable(n, held=False) for n in (1999, 2000)], [False, True])
        self.assertFalse(bo.reclaimable(2001, held=True, oom=True))
        self.assertTrue(bo.sleep_ready(500))
        self.assertFalse(bo.sleep_ready(501))

    def test_V12_fence_order(self):
        bo = vm.BufferObject()
        for ring, serial in ((0, 1), (1, 1), (0, 2)):
            self.assertTrue(bo.submit(ring, serial))
        bo.complete(1, 1, 10)
        bo.complete(0, 2, 20)
        self.assertFalse(bo.complete(0, 2, 21))
        self.assertFalse(bo.sleep_ready(500))
        self.assertFalse(bo.reclaimable(2100, held=False, oom=True))
        self.assertTrue(bo.complete(0, 1, 2200))
        self.assertTrue(bo.reclaimable(2200, held=False, oom=True))
        self.assertFalse(bo.reclaimable(2200, held=False))
