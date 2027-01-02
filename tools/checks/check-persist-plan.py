#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate a local mock persistence plan. This script never accesses devices."""
import argparse
import hashlib
import json
import re
import sys
import unittest
from pathlib import Path


HEX64 = re.compile(r"[0-9a-f]{64}\Z")


NAME = re.compile(r"[a-z0-9][a-z0-9._-]*")
PLAN_FIELDS = {"mode", "hardware_status", "capacity_blocks", "protected_partitions", "planned_extents"}
EXTENT_FIELDS = {"name", "slot", "first_block", "last_block", "calibration"}
PROTECTED_FIELDS = EXTENT_FIELDS | {"number", "protected", "write_allowed", "backup"}
HARDWARE_STATUS = "待对照 muyu 实时 FDT/厂商模块核实"
REPORT = "host-only: synthetic digest consistency only, no real backup evidence or write authorization"


def unique_object(pairs):
    obj = {}
    for key, value in pairs:
        if key in obj:
            raise ValueError("duplicate JSON key")
        obj[key] = value
    return obj


def parse_plan(data):
    return json.loads(data, object_pairs_hook=unique_object)


def require_fields(obj, fields, label):
    if not isinstance(obj, dict) or obj.keys() != fields:
        raise ValueError(f"{label} has missing or unknown fields")


def extent(record, capacity, names):
    name, slot = record["name"], record["slot"]
    if not isinstance(name, str) or not NAME.fullmatch(name) or name in names:
        raise ValueError("names must be unique canonical lowercase ASCII identifiers")
    if slot not in ("a", "b", "none"):
        raise ValueError("slot must be a, b, or none")
    if name.endswith(("_a", "_b")) and name[-1] != slot:
        raise ValueError("slot contradicts name suffix")
    if type(record["calibration"]) is not bool:
        raise ValueError("calibration must be boolean")
    first, last = record["first_block"], record["last_block"]
    if type(first) is not int or type(last) is not int or not 0 <= first <= last < capacity:
        raise ValueError("extent is outside capacity")
    names.add(name)
    return first, last


def validate(plan):
    """Only a host-only mock with no planned operations can pass."""
    require_fields(plan, PLAN_FIELDS, "plan")
    if plan["mode"] != "ram-only":
        raise ValueError("mode must be ram-only")
    if plan["hardware_status"] != HARDWARE_STATUS:
        raise ValueError("hardware_status must retain the required verification note")
    capacity = plan["capacity_blocks"]
    if type(capacity) is not int or capacity <= 0:
        raise ValueError("capacity_blocks must be a positive integer")
    partitions = plan["protected_partitions"]
    if not isinstance(partitions, list) or len(partitions) != 31:
        raise ValueError("exactly 31 protected partition records are required")

    names, protected = set(), {}
    for part in partitions:
        require_fields(part, PROTECTED_FIELDS, "protected partition")
        number = part["number"]
        if type(number) is not int or not 1 <= number <= 31 or number in protected:
            raise ValueError("partition numbers must uniquely cover 1..31")
        protected[number] = extent(part, capacity, names)
        if part["protected"] is not True or part["write_allowed"] is not False:
            raise ValueError("all protected partitions including calibration must be read-only")
        backup = part["backup"]
        require_fields(backup, {"sha256", "readback_sha256"}, "mock backup")
        digest = backup["sha256"]
        if not isinstance(digest, str) or not HEX64.fullmatch(digest) or digest != backup["readback_sha256"]:
            raise ValueError("mock backup SHA-256 must match its readback SHA-256")
    for number in range(2, 32):
        if protected[number][0] != protected[number - 1][1] + 1:
            raise ValueError("protected extents must be contiguous and disjoint in number order")

    # Diagnose malformed mock records without allowing even valid geometry in RAM mode.
    targets = plan["planned_extents"]
    if not isinstance(targets, list):
        raise ValueError("planned_extents must be a list")
    ranges = []
    for target in targets:
        require_fields(target, EXTENT_FIELDS, "target")
        first, last = extent(target, capacity, names)
        if target["slot"] == "b":
            raise ValueError("slot b targets are forbidden")
        if target["calibration"]:
            raise ValueError("calibration targets are forbidden")
        if any(first <= end and start <= last for start, end in protected.values()):
            raise ValueError("target overlaps a protected extent")
        ranges.append((first, last))
    ranges.sort()
    for left, right in zip(ranges, ranges[1:]):
        if left[1] >= right[0]:
            raise ValueError("target extents overlap")
    if targets:
        raise ValueError("ram-only requires empty planned_extents")
    return True


def fixture():
    digest = hashlib.sha256(b"offline-mock").hexdigest()
    return {
        "mode": "ram-only",
        "hardware_status": HARDWARE_STATUS,
        "capacity_blocks": 1000,
        "protected_partitions": [
            {"number": i, "name": "stock-%02d" % i, "slot": "a" if i % 2 else "none",
             "first_block": i * 10, "last_block": i * 10 + 9, "protected": True,
             "write_allowed": False, "calibration": i == 7,
             "backup": {"sha256": digest, "readback_sha256": digest}}
            for i in range(1, 32)
        ],
        "planned_extents": [],
    }


def mock_target(**changes):
    return dict({"name": "mock", "slot": "none", "calibration": False,
                 "first_block": 400, "last_block": 499}, **changes)


class PlanTests(unittest.TestCase):
    def reject(self, plan, reason):
        with self.assertRaisesRegex(ValueError, reason):
            validate(plan)

    def test_r08_valid_readonly_b_and_exact_capacity(self):
        plan = fixture()
        plan["capacity_blocks"] = 320
        plan["protected_partitions"][6].update(name="sensor_b", slot="b")
        plan["protected_partitions"].reverse()
        self.assertTrue(validate(parse_plan(json.dumps(plan))))

    def test_r08_count_and_identity(self):
        for size in (30, 32):
            plan = fixture()
            parts = plan["protected_partitions"]
            plan["protected_partitions"] = (parts + parts)[:size]
            self.reject(plan, "31")
        for number in (2, True, 0, -1, 32, 1.0):
            plan = fixture()
            plan["protected_partitions"][0]["number"] = number
            self.reject(plan, "number")
        for name in ("stock-02", "STOCK-02", "stock-02 ", "", None):
            plan = fixture()
            plan["protected_partitions"][0]["name"] = name
            self.reject(plan, "names")
        plan = fixture()
        plan["planned_extents"] = [mock_target(name="stock-02")]
        self.reject(plan, "names")

    def test_r09_slot_and_name(self):
        for slot in ("b", "B", " b", "b ", "A", "none ", None, False, ""):
            self.reject(dict(fixture(), planned_extents=[mock_target(slot=slot)]), "slot")
        for name, slot in (("bad_b", "none"), ("bad_b", "a"), ("bad_a", "b"),
                           ("bad_B", "a"), ("bad_b ", "a"), ("", "none")):
            record = mock_target(name=name, slot=slot)
            self.reject(dict(fixture(), planned_extents=[record]), "slot|names")
            plan = fixture()
            plan["protected_partitions"][0].update(name=name, slot=slot)
            self.reject(plan, "slot|names")

    def test_r09_required_fields_and_readonly(self):
        for key in EXTENT_FIELDS:
            target = mock_target()
            del target[key]
            self.reject(dict(fixture(), planned_extents=[target]), "fields")
        for key in PROTECTED_FIELDS:
            plan = fixture()
            del plan["protected_partitions"][0][key]
            self.reject(plan, "fields")
        for value in (0, 1, "false", None):
            plan = fixture()
            plan["protected_partitions"][0]["calibration"] = value
            self.reject(plan, "calibration")
            self.reject(dict(fixture(), planned_extents=[mock_target(calibration=value)]), "calibration")
        self.reject(dict(fixture(), planned_extents=[mock_target(calibration=True)]), "calibration")
        for change in ({"write_allowed": True}, {"write_allowed": 0}, {"protected": 1}, {"protected": False}):
            plan = fixture()
            plan["protected_partitions"][6].update(change)
            self.reject(plan, "read-only")

    def test_r10_digest_and_readback(self):
        for key in ("sha256", "readback_sha256"):
            plan = fixture()
            del plan["protected_partitions"][0]["backup"][key]
            self.reject(plan, "fields")
            for value in (None, "0" * 64, "a" * 63, "a" * 65, "A" * 64, "g" * 64):
                plan = fixture()
                plan["protected_partitions"][0]["backup"][key] = value
                self.reject(plan, "readback")
        for value in (None, "A" * 64, "a" * 63, "g" * 64):
            plan = fixture()
            plan["protected_partitions"][0]["backup"] = dict(sha256=value, readback_sha256=value)
            self.reject(plan, "readback")

    def test_r11_capacity_and_geometry(self):
        for capacity in (False, 0, -1, 319, 1000.0):
            self.reject(dict(fixture(), capacity_blocks=capacity), "capacity")
        for change in ({"first_block": False}, {"last_block": True}, {"first_block": -1},
                       {"last_block": -1}, {"last_block": 1000}, {"first_block": 500}):
            plan = fixture()
            plan["protected_partitions"][0].update(change)
            self.reject(plan, "capacity")
            self.reject(dict(fixture(), planned_extents=[mock_target(**change)]), "capacity")
        for first in (19, 21):
            plan = fixture()
            plan["protected_partitions"][1]["first_block"] = first
            self.reject(plan, "contiguous")

    def test_r11_closed_intervals(self):
        for start in (10, 319):
            self.reject(dict(fixture(), planned_extents=[mock_target(first_block=start)]), "overlaps")
        for start, reason in ((499, "overlap"), (500, "requires empty")):
            targets = [mock_target(), mock_target(name="other", first_block=start, last_block=999)]
            self.reject(dict(fixture(), planned_extents=targets), reason)
        targets = [mock_target(), mock_target(first_block=600, last_block=699)]
        self.reject(dict(fixture(), planned_extents=targets), "names")

    def test_r12_duplicate_keys(self):
        for data in ('{"mode":"ram-only","mode":"ram-only"}', '{"backup":[{"a":0,"a":1}]}'):
            with self.assertRaisesRegex(ValueError, "duplicate"):
                parse_plan(data)

    def test_r12_closed_ram_schema(self):
        for key in PLAN_FIELDS:
            plan = fixture()
            del plan[key]
            self.reject(plan, "fields")
        self.reject(dict(fixture(), mode="other"), "ram-only")
        self.reject(dict(fixture(), hardware_status="verified"), "hardware_status")
        self.reject(dict(fixture(), planned_extents=None), "list")
        self.reject(dict(fixture(), planned_extents=[mock_target()]), "requires empty")
        self.reject(dict(fixture(), operation=None), "fields")
        self.reject(dict(fixture(), planned_extents=[mock_target(operation=None)]), "fields")
        for nested in (False, True):
            plan = fixture()
            record = plan["protected_partitions"][0]
            (record["backup"] if nested else record)["operation"] = None
            self.reject(plan, "fields")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("plan", nargs="?", type=Path, help="local mock JSON plan")
    parser.add_argument("--self-test", action="store_true", help="run positive and negative unittest cases")
    args = parser.parse_args()
    if args.self_test:
        print(REPORT, file=sys.stderr)
        suite = unittest.defaultTestLoader.loadTestsFromTestCase(PlanTests)
        return 0 if unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful() else 1
    if args.plan is None:
        parser.error("provide a local mock JSON plan or --self-test")
    try:
        validate(parse_plan(args.plan.read_text(encoding="utf-8")))
    except (OSError, UnicodeError, json.JSONDecodeError, ValueError) as error:
        print("persist mock plan rejected: %s" % error, file=sys.stderr)
        return 1
    print("persist mock plan accepted:", REPORT)
    return 0


if __name__ == "__main__":
    sys.exit(main())
