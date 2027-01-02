#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Plan a seeded muyu RAM boot as JSON. Only explicit verify runs offline checks."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tomllib

ROOT = Path(__file__).resolve().parents[1]
# Both modules guard main(). Use only the pure argument helpers and preview
# console addresses from tools/build --dry-run, never the build entry points.
BUILD = runpy.run_path(str(ROOT / "tools/build"))
SPLIT = runpy.run_path(str(ROOT / "tools/boot/boot-build-kc.py"))["split_boot_args"]
STAGES = ("check-host", "fetch-inputs", "build", "verify")
RAM = {"data-persist": "0", "piano-nvram-log": "0"}
# Keep the planner's override surface narrow. In particular, never forward
# arbitrary storage, mount, write-window or alternative root arguments.
NUMERIC = set("""
    vm_compression_limit piano-reset-after sheng-gpu-power
    piano-dpu piano-dpu-flip piano-dpu-ubwc piano-dpu-cursor piano-dpu-smmu
    piano-dpu-clean-skip piano-dpu-clean-threads native-gop-display-flip-lossless
    piano-wifi-iova piano-usbhost muyu-power muyu-audio piano-cpuidle muyu-touch-irq
    piano-video piano-video-vt piano-video-vp9 muyu-cpufreq muyu-cpufreq-mid
    muyu-cpufreq-prime muyu-cpufreq-idle muyu-bus-dcvs muyu-rpmh-unproxy
""".split())


def boot_preview(board, overrides):
    base = BUILD["build_boot_args"](0xA7000000, 0x100000, seeded=True)
    gpu = board["gpu"]["defaults"]
    # The planner explicitly requests the board's display policy via
    # --boot-arg. The underlying builder does not read gpu.defaults itself.
    display = [f"piano-dpu-ubwc={gpu['dpu_ubwc']}", f"piano-dpu-cursor={gpu['dpu_hw_cursor']}"]
    tokens, sources = {}, {}
    for source, args in (("default", base.split() + ["piano-nvram-log=0"]),
                         ("board.toml", display), ("override", overrides)):
        for token in args:
            key, _, value = token.partition("=")
            if not BUILD["BOOT_ARG"].fullmatch(token):
                raise ValueError("invalid boot argument")
            if key in RAM:
                if value != RAM[key]:
                    raise ValueError(f"pure RAM requires {key}=0")
            elif source != "default" and (key not in NUMERIC or not value.isdecimal()):
                raise ValueError(f"unsupported RAM override: {key}")
            tokens[key], sources[key] = token, source
    if any(tokens.get(k) != f"{k}=0" for k in RAM):
        raise ValueError("missing RAM defaults")
    line = " ".join(tokens.values())
    head, tail = SPLIT(line)
    return {
        "boot_args": line, "boot_arg_sources": sources, "boot_args_bytes": len(line),
        "command_line": head.decode("ascii"), "adt_tail": tail,
        "warnings": ["CommandLine split, inspect the full kern.piano_bootargs"] if tail else [],
    }


def manifest(overrides, stage=None, dry_run=False):
    board = tomllib.loads((ROOT / "boards/muyu/board.toml").read_text())
    preview = boot_preview(board, overrides)
    locks = {p.relative_to(ROOT).as_posix(): hashlib.sha256(p.read_bytes()).hexdigest()
             for p in sorted((ROOT / "pins").glob("*.lock.toml"))}
    if not locks:
        raise ValueError("no input locks found")
    checks = [["tools/checks/check-pins.py"], ["tools/checks/check-patch-series.py"],
              ["tools/checks/check-page-assumptions.py"], ["tools/checks/check-persist-plan.py", "--self-test"],
              ["tools/checks/check-porting.py"], ["tools/checks/check-boot-args.py", "--boot-args", preview["boot_args"]]]
    run_checks = stage == "verify" and not dry_run
    result = {
        "evidence": "host-only", "dry_run": not run_checks,
        "git_sha": subprocess.check_output(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True).strip(),
        "lock_sha256": locks, "page_profile": "mixed16k", "data_persist": 0, "piano_nvram_log": 0,
        "mount_esp": False, "seeded": True, "profile": "bringup",
        "board_adt_defaults": board["adt"]["defaults"]["u32"], **preview,
        "stages": list(STAGES) if stage is None else [stage],
        "plan": {
            "check-host": ["tools/check-host.sh --inputs <inputs>"],
            "fetch-inputs": ["tools/fetch-inputs.py verify --cache <cache>"],
            "build": ["tools/build collection", "tools/build-muyu-volumes.sh",
                      "tools/build native-metal-v2", "tools/build boot --data-seed <seed> --trust-cache <trust>"],
            "verify": [args[0] for args in checks],
        },
    }
    if run_checks:
        result["checks"] = {}
        for args in checks:
            result["checks"][args[0]] = subprocess.check_output(
                [sys.executable, "-B", *args], text=True, cwd=ROOT).strip()
    return result


def self_test():
    from unittest import TestCase
    from unittest.mock import patch

    test = TestCase()
    board = {"gpu": {"defaults": {"dpu_ubwc": 1, "dpu_hw_cursor": 0}}}
    sample = boot_preview(board, ["piano-dpu-ubwc=2", "piano-dpu-ubwc=0"])
    test.assertIn("piano-dpu-ubwc=0", sample["boot_args"].split())
    test.assertEqual(sample["boot_args"].count("piano-dpu-ubwc="), 1)
    test.assertIn("piano-dpu-cursor=0", sample["boot_args"].split())
    test.assertEqual(sample["boot_arg_sources"]["piano-dpu-ubwc"], "override")
    test.assertEqual(sample["boot_arg_sources"]["piano-dpu-cursor"], "board.toml")
    test.assertTrue(boot_preview(board, ["piano-dpu=" + "1" * 900])["warnings"])
    with test.assertRaisesRegex(ValueError, "4095"):
        boot_preview(board, ["piano-dpu=" + "1" * 4096])
    for bad in ("data-persist=1", "data-persist=2", "piano-nvram-log=1", "mount-esp=1",
                "esp", "native-ufs-rw=1", "piano-dpu=1 data-persist=2", "data_persist=1"):
        with test.assertRaises(ValueError):
            manifest([bad, "data-persist=0"], "verify")
    with patch.object(subprocess, "check_output", return_value="a" * 40) as call:
        for stage in (None, *STAGES):
            data = json.loads(json.dumps(manifest([], stage, dry_run=stage == "verify")))
            test.assertTrue(data["dry_run"])
            test.assertEqual(data["evidence"], "host-only")
            test.assertEqual(data["stages"], [stage] if stage else list(STAGES))
            test.assertNotIn("checks", data)
            call.assert_called_once_with(["git", "rev-parse", "HEAD"], cwd=ROOT, text=True)
            call.reset_mock()
    print("repro merge, length, RAM policy and dry-run tests passed")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("stage", nargs="?", choices=STAGES, help="default: plan all four stages")
    parser.add_argument("--dry-run", "--plan", action="store_true", help="plan only, even for verify")
    parser.add_argument("--boot-arg", action="append", default=[], metavar="KEY=VALUE",
                        help="repeatable numeric RAM override")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        if args.stage or args.boot_arg or args.dry_run:
            parser.error("use --self-test alone")
        self_test()
        return
    try:
        print(json.dumps(manifest(args.boot_arg, args.stage, args.dry_run), indent=2))
    except (ValueError, OSError, KeyError, subprocess.CalledProcessError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
