# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Declaration-only CLI and boot choices. SM8635 待对照 muyu 实时 FDT/厂商模块核实。"""

from dataclasses import dataclass
import hashlib
import json
import re


verification_level = "host-only"
STAGES = ("check-host", "fetch-inputs", "build", "verify")
DEFAULTS = dict(board="muyu", mode="ram-only", page_profile="mixed16k", offline=True,
                plan_only=True, vm_compression_limit=163840, target="ram")
RAM = dict(data_persist=0, piano_nvram_log=0, esp_mounted=False, reboot_count=0,
           sdam_writes=0, rtc_writes=0, verification_level=verification_level)
ARTIFACTS = ("boot", "kc", "kernel", "metal", "volume")
POLICY = "aw88261-strict-stock-profile0-v1"


def digest(value):
    return isinstance(value, str) and bool(re.fullmatch("[a-f0-9]{64}", value))


def canonical(value):
    return json.dumps(value, sort_keys=True, separators=(",", ":"), allow_nan=False)


def require(condition, reason):
    if not condition:
        raise ValueError(reason)


def parameters(pairs):
    """Consume ordered pairs to reject duplicate overrides before normalization."""
    seen = set()
    for key, value in pairs:
        require(key in DEFAULTS and key not in seen, "unknown or repeated option")
        expected = DEFAULTS[key]
        require(type(value) is type(expected) and value == expected, "unsafe option")
        seen.add(key)
    return DEFAULTS.copy()


def acf_key(approved):
    require(digest(approved), "missing ACF approval")
    return hashlib.sha256(canonical([POLICY, "--strict-stock", approved]).encode()).hexdigest()


def plan(*, tools, locks, inputs, approved, cache_key, options=()):
    """Inputs and locks contain mock digests only. No executors are registered."""
    config = parameters(options)
    require(set(tools) == {"python", "compiler"} and
            all(type(v) is str and v.strip() for v in tools.values()), "host tools")
    require(set(locks) == {"kernel", "metal", "acf"} and
            all(digest(v) for v in locks.values()) and inputs == locks, "locked inputs")
    require(inputs["acf"] == approved and acf_key(approved) == cache_key, "ACF policy")
    return dict(stages=STAGES, parameters=config, toolchain=dict(tools),
                locks=dict(locks), acf_policy=POLICY, cache_key=cache_key,
                verification_level=verification_level)


def manifest(*, build_plan, source, patches, expected, artifacts, report):
    """Return a canonical string. Patch order is significant, artifact order is not."""
    require(digest(source) and patches and all(digest(p) for p in patches)
            and len(set(patches)) == len(patches), "source or patch chain")
    require(build_plan == plan(tools=build_plan["toolchain"], locks=build_plan["locks"],
                               inputs=build_plan["locks"], approved=build_plan["locks"]["acf"],
                               cache_key=build_plan["cache_key"],
                               options=build_plan["parameters"].items()), "plan drift")
    require(set(report) == set(RAM) and all(type(report[k]) is type(v) and report[k] == v
                                             for k, v in RAM.items()), "RAM proof")
    require(set(expected) == set(ARTIFACTS), "expected artifact set")
    indexed = {}
    for item in artifacts:
        require(set(item) == {"name", "sha256", "signed", "start", "size"}, "artifact schema")
        name = item["name"]
        require(name in expected and name not in indexed, "unknown or duplicate artifact")
        require(digest(item["sha256"]) and item["sha256"] == expected[name]
                and item["signed"] is True, "artifact proof")
        start, size = item["start"], item["size"]
        require(type(start) is int and type(size) is int and start >= 0 and size > 0
                and start + size <= 1 << 64, "segment range")
        indexed[name] = item
    require(indexed.keys() == expected.keys(), "missing artifact")
    end = 0
    for item in sorted(indexed.values(), key=lambda a: a["start"]):
        require(item["start"] >= end, "segment overlap")
        end = item["start"] + item["size"]
    return canonical(dict(build_plan, source=source, patches=patches, artifacts=indexed,
                          verification=report))


def verify(encoded, **declarations):
    require(encoded == manifest(**declarations), "manifest mismatch")
    return True


@dataclass(frozen=True)
class Entry:
    name: str
    version: str
    sha256: str
    rollback: str | None = None
    mode: str = "ram-only"


def select(entries, trusted, requested=None, *, timeout=False):
    """Resolve a mock ID only. All rollback chains must terminate at safe."""
    table = {}
    for entry in entries:
        require(entry.name and entry.name not in table and entry.mode == "ram-only", "entry")
        table[entry.name] = entry
    require("safe" in table and table["safe"].rollback is None, "safe entry")
    for name in table:
        seen = set()
        while name != "safe":
            require(name in table and name not in seen, "broken rollback")
            seen.add(name)
            name = table[name].rollback

    def valid(entry):
        return (bool(entry.version) and digest(entry.sha256) and
                trusted.get(entry.name) == (entry.version, entry.sha256))

    require(valid(table["safe"]), "invalid safe entry")
    name = "safe" if timeout or requested not in table else requested
    while not valid(table[name]):
        name = table[name].rollback
    return name


def esp_preview(record, expected_digest, minimum):
    size = record.get("capacity")
    available = (set(record) == {"identity", "version", "capacity", "sha256", "mounted"}
                 and record["identity"] == "macos_esp" and record["version"] == "mock-v1"
                 and type(size) is int and type(minimum) is int and size >= minimum > 0
                 and digest(expected_digest) and record["sha256"] == expected_digest
                 and record["mounted"] is False)
    return dict(available=available, executable=False, verification_level=verification_level)
