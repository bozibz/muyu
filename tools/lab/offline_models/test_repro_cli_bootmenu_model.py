# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic inputs only. SM8635 待对照 muyu 实时 FDT/厂商模块核实。"""

from dataclasses import replace
from hashlib import sha256
import unittest

import repro_cli_bootmenu_model as model


verification_level = "host-only"


def setUpModule():
    print(f'R01-R07/R13-R15 verification_level = "{verification_level}"')


def fingerprint(label):
    return sha256(label.encode()).hexdigest()


class ReproTests(unittest.TestCase):
    def setUp(self):
        locks = {k: fingerprint(k) for k in ("acf", "kernel", "metal")}
        self.args = dict(tools={"python": "3", "compiler": "mock"}, locks=locks,
                         inputs=locks.copy(), approved=locks["acf"],
                         cache_key=model.acf_key(locks["acf"]))

    def reject(self, **changes):
        with self.assertRaises(ValueError):
            model.plan(**(self.args | changes))

    def test_R01_host(self):
        self.reject(tools={"python": "3"})
        self.reject(inputs={})
        self.assertEqual(model.plan(**self.args)["stages"],
                         ("check-host", "fetch-inputs", "build", "verify"))

    def test_R02_drift(self):
        self.reject(inputs=self.args["inputs"] | {"kernel": fingerprint("old")})
        self.reject(locks={})
        for key, value in (("offline", False), ("update_locks", True), ("network", True)):
            self.reject(options=[(key, value)])

    def test_R03_isolation(self):
        for key, value in (("target", "t1-kext"), ("executor", "privileged"),
                           ("plan_only", False)):
            self.reject(options=[(key, value)])
        self.reject(inputs=self.args["inputs"] | {"t1-kext": fingerprint("extra")})

    def test_R04_options(self):
        for key, value in (("page_profile", "4k"), ("vm_compression_limit", 1),
                           ("mode", "persistent"), ("offline", 1), ("data_persist", 1)):
            self.reject(options=[(key, value)])
        self.reject(options=[("board", "muyu")] * 2)

    def test_R05_strict_acf(self):
        self.reject(cache_key=fingerprint("legacy"))
        changed = self.args["inputs"] | {"acf": fingerprint("unapproved")}
        self.reject(inputs=changed, locks=changed, cache_key=model.acf_key(changed["acf"]))

    def declarations(self):
        expected = {name: fingerprint(name) for name in model.ARTIFACTS}
        items = [dict(name=name, sha256=value, signed=True, start=i * 64, size=64)
                 for i, (name, value) in enumerate(expected.items())]
        return dict(build_plan=model.plan(**self.args), source=fingerprint("source"),
                    patches=[fingerprint("first"), fingerprint("next")],
                    expected=expected, artifacts=items, report=model.RAM.copy())

    def test_R06_determinism_and_proofs(self):
        data = self.declarations()
        encoded = model.manifest(**data)
        items = data["artifacts"]
        items.reverse()
        self.assertTrue(model.verify(encoded, **data))
        with self.assertRaises(ValueError):
            model.verify(encoded, **(data | {"patches": data["patches"][::-1]}))
        for bad in (items[:-1], items + items[:1]):
            with self.assertRaises(ValueError):
                model.manifest(**(data | {"artifacts": bad}))
        for change in (dict(signed=False), dict(sha256=fingerprint("wrong")),
                       dict(start=0), dict(size=-1), dict(size=1 << 64)):
            with self.assertRaises(ValueError):
                model.manifest(**(data | {"artifacts": [items[0] | change] + items[1:]}))

    def test_R07_ram_evidence(self):
        data = self.declarations()
        for key in data["report"]:
            for value in (None, True, 1, "ram-verified"):
                with self.assertRaises(ValueError):
                    model.manifest(**(data | {"report": model.RAM | {key: value}}))


class MenuTests(unittest.TestCase):
    def setUp(self):
        self.safe = model.Entry("safe", "v1", fingerprint("safe"))
        self.alt = model.Entry("alt", "v1", fingerprint("alt"), "safe")
        self.approved = {e.name: (e.version, e.sha256) for e in (self.safe, self.alt)}

    def test_R13_ram_default(self):
        entries = [self.safe, self.alt]
        self.assertEqual(model.select(entries, self.approved), "safe")
        self.assertEqual(model.select(entries, self.approved, "alt"), "alt")
        self.assertEqual(model.select(entries, self.approved, "alt", timeout=True), "safe")
        with self.assertRaises(ValueError):
            model.select(entries + [self.safe], self.approved)
        with self.assertRaises(ValueError):
            model.select(entries, {})

    def test_R14_rollback(self):
        for bad in (replace(self.alt, version="old"), replace(self.alt, sha256=fingerprint("bad"))):
            self.assertEqual(model.select([self.safe, bad], self.approved, "alt"), "safe")
        for targets in ([replace(self.alt, rollback="alt")], [replace(self.alt, rollback="missing")],
                        [replace(self.alt, rollback="next"), replace(self.alt, name="next", rollback="alt")]):
            with self.assertRaises(ValueError):
                model.select([self.safe] + targets, self.approved)

    def test_R15_preview_only(self):
        token = fingerprint("mock")
        record = dict(identity="macos_esp", version="mock-v1", capacity=64,
                      sha256=token, mounted=False)
        result = model.esp_preview(record, token, 64)
        self.assertTrue(result["available"])
        self.assertFalse(result["executable"])
        for field in record:
            partial = record.copy()
            del partial[field]
            self.assertFalse(model.esp_preview(partial, token, 64)["available"])
        for change in (dict(mounted=True), dict(capacity=63), dict(sha256=fingerprint("bad"))):
            self.assertFalse(model.esp_preview(record | change, token, 64)["available"])
