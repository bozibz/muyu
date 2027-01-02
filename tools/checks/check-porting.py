#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
import argparse
from datetime import datetime
import json
from pathlib import Path
import re
import tomllib

ROOT = Path(__file__).resolve().parents[2]


def require(ok, field):
    if not ok:
        raise ValueError(field)


def entries(value):
    return isinstance(value, list) and value and all(isinstance(v, str) and v.strip() for v in value)


def validate_capture(area, key):
    # The raw log stays private. Reviewers must compare its digest and the
    # redacted reference against the actual device run before promotion.
    require(entries(area.get("evidence")), f"{key} device evidence reference")
    for field, size in (("image_sha256", 64), ("git_sha", 40), ("raw_output_sha256", 64)):
        value = area.get(field)
        require(isinstance(value, str) and re.fullmatch(f"[0-9a-f]{{{size}}}", value)
                and value != "0" * size, f"{key} {field}")
    utc = area.get("utc")
    require(isinstance(utc, str) and re.fullmatch(
        r"[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9]{2}:[0-9]{2}:[0-9]{2}(?:\.[0-9]+)?Z", utc),
        f"{key} UTC timestamp")
    datetime.fromisoformat(utc)


def validate_ram_constraints(record, key):
    for field in ("data_persist", "piano_nvram_log", "reboot_count"):
        value = record.get(field)
        require(type(value) is int and value == 0, f"{key} {field} must be 0")
    require(record.get("esp_mounted") is False, f"{key} esp_mounted must be false")


def validate_report(report, key):
    require(isinstance(report, dict), f"{key} expected a JSON object")
    require(type(report.get("schema_version")) is int and report["schema_version"] == 1,
            f"{key} schema_version")
    require(report.get("mode") == "ram", f"{key} mode")
    validate_ram_constraints(report, key)
    level = report.get("verification_level")
    require(level in ("host-only", "ram-verified"), f"{key} verification_level")
    if level == "ram-verified":
        require(not report.get("synthetic"), f"{key} synthetic reports must be host-only")
        validate_capture(report, key)


def self_test():
    sample = dict(evidence=["redacted capture reference"], git_sha="a" * 40,
                  image_sha256="b" * 64, raw_output_sha256="c" * 64,
                  utc="2026-01-01T00:00:00Z")
    validate_capture(sample, "sample")
    for change in (dict(evidence=[]), dict(git_sha="abc"), dict(image_sha256="0" * 64),
                   dict(raw_output_sha256=None), dict(utc="2026-02-30T00:00:00Z"),
                   dict(utc="2026-01-01T00:00:00+01:00Z")):
        try:
            validate_capture(sample | change, "sample")
        except ValueError:
            continue
        raise AssertionError("invalid device evidence accepted")
    host = dict(schema_version=1, mode="ram", verification_level="host-only",
                data_persist=0, piano_nvram_log=0, esp_mounted=False, reboot_count=0)
    device = host | sample | {"verification_level": "ram-verified"}
    validate_report(host, "host")
    validate_report(device, "device")
    for field in ("data_persist", "piano_nvram_log", "esp_mounted", "reboot_count"):
        invalid = (True, 0) if field == "esp_mounted" else (1, False, 0.0)
        for value in invalid:
            try:
                validate_report(device | {field: value}, "device")
            except ValueError:
                continue
            raise AssertionError(f"invalid {field} accepted")
    for bad in (host | {"mode": "installed"}, host | {"verification_level": "host-verified"},
                host | {"verification_level": "ram-verified"}, device | {"synthetic": True},
                {k: v for k, v in device.items() if k != "reboot_count"}):
        try:
            validate_report(bad, "report")
        except ValueError:
            continue
        raise AssertionError("invalid RAM report accepted")
    print("device evidence and RAM report checks passed")


def validate(data):
    require(type(data.get("schema_version")) is int and data["schema_version"] == 2, "schema_version")
    device = data.get("device")
    require(isinstance(device, dict) and device.get("name") == "muyu"
            and device.get("soc") == "SM8635", "device.name/soc")
    seen = set()
    require(isinstance(data.get("area"), list), "[[area]]")
    for a in data["area"]:
        require(isinstance(a, dict), "invalid area")
        key = a.get("id")
        require(isinstance(key, str) and re.fullmatch(r"[a-z][a-z0-9_-]*", key), f"id {key}")
        require(key not in seen, f"duplicate {key}")
        seen.add(key)
        status = a.get("status")
        require(status in ("planned", "code-written", "host-verified", "ram-verified",
                           "installed-verified"), f"{key} status")
        for field in ("title", "review"):
            require(isinstance(a.get(field), str) and a[field].strip(), f"{key} {field}")
        if a.get("legacy_status"):
            require(a.get("evidence_incomplete") is True or status in ("ram-verified", "installed-verified"),
                    f"{key} historical evidence")
        if status in ("ram-verified", "installed-verified"):
            require(not a.get("evidence_incomplete"), f"{key} incomplete device evidence")
            validate_capture(a, key)
            if status == "ram-verified":
                require(a.get("mode", "ram") == "ram" and not a.get("synthetic"), f"{key} RAM evidence")
                validate_ram_constraints(a, key)
        require(entries(a.get("next_action")), f"{key} next_action")
        for name in ("sources", "findings", "evidence", "paths"):
            if name in a:
                require(entries(a[name]), f"{key} {name}")
        for path in a.get("paths", []):
            require(not Path(path).is_absolute() and ".." not in Path(path).parts
                    and (ROOT / path).resolve().is_relative_to(ROOT) and (ROOT / path).exists(), f"{key} paths")
        if status.endswith("-verified") or status == "code-written":
            require(a.get("evidence") or (a.get("sources") and a.get("findings")), f"{key} evidence")
        if "verification_level" in a:
            require(status in a["verification_level"].split(" + "), f"{key} verification_level")
    for key in ("gpu_adreno735", "thermal_safety", "muyu_thermal_governor",
                "battery_charging_sm8635", "video_iris_sm8635", "cpuidle",
                "muyu_adsp_core", "wifi_wcn7850"):
        require(key in seen, f"missing {key}")
    return len(seen)


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("path", nargs="?", type=Path, default=Path(__file__).resolve().parents[2] / "porting.toml")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        self_test()
        raise SystemExit(0)
    try:
        count = validate(tomllib.loads(args.path.read_text()))
        history = Path(__file__).resolve().parents[2] / "docs/wifi/wifi-history.toml"
        archive = tomllib.loads(history.read_text()).get("area", [])
        ids = {item.get("id") for item in archive}
        require(len(archive) == len(ids) == 128 and all(isinstance(k, str) and k.startswith("wifi_") for k in ids),
                "Wi-Fi archive missing or duplicated entries")
        for i, item in enumerate(archive):
            require(isinstance(item, dict) and isinstance(item.get("status"), str), f"wifi-history area {i} status")
            if item.get("sources") is not None:
                require(entries(item["sources"]), f"wifi-history area {i} sources")
            if item.get("findings") is not None:
                require(entries(item["findings"]), f"wifi-history area {i} findings")
            require(entries(item.get("next_action")), f"wifi-history area {i} next_action")
        reports = sorted((ROOT / "reports").glob("*.json"))
        for path in reports:
            require(path.is_file() and not path.is_symlink(), f"invalid report {path.name}")
            try:
                report = json.loads(path.read_text(encoding="utf-8"))
            except ValueError as error:
                raise ValueError(f"{path.name}: {error}") from error
            validate_report(report, path.name)
        print(count, "areas checked,", len(ids), "archived Wi-Fi entries,", len(reports), "RAM reports")
    except (OSError, ValueError) as error:
        parser.error(str(error))
