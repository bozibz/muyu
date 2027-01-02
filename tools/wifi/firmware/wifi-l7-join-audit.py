#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Pure-offline PMK8550 sleep clock default audit & Level 7 join-path verifier.

Verifies:
  1. Default PMK8550 GPIO 3 func1 (32.768 kHz alt_sleep_clk) promotion in
     `WifiSurvey.h` and `PianoWifi.cpp`:
     - `gArgs.pmkSleepClk` defaults to `1` (`piano-wifi-pmk-sleep-clk=0` opt-out).
     - `reportPmic()` (Level 1 survey) issues zero SPMI writes.
     - `ensurePmk8550SleepClk()` runs in `runCalPass` and `runPass` under
       `piano_wcn_pmu_lock` right before `powerUp`.
     - `configurePmk8550SleepClk()` has idempotent `already configured` early exit
       and preserves `kPmk8550SleepClkWrites[5]`.
  2. Level 7 WMI command order and TLV payload byte lengths (`WifiHw.h`,
     `WifiAssoc.h`, `WifiSta.h`) against Android `kprobe_cold_init.txt` and
     `qca_cld3_kiwi_v2.ko` (`send_vdev_up_cmd_tlv`, `send_peer_assoc_cmd_tlv`):
     - 8/10 exact TLV length matches (`0x6001` 32 B, `0x6004` 24 B, `0x6013` 40 B,
       `0x5021` 76 B, `0x5019` 20 B, `0x5003` 180 B, `0x7008` 92/124 B, `0x5009` 124 B).
     - 2 recorded Kiwi v2 trailing-word watch-items (`VDEV_UP` 36 B vs 40 B;
       `PEER_ASSOC` fixed struct 248 B vs 252 B, 428 B total on stock).
  3. Level 6 -> 7 -> 8 handoff & debug-arg hygiene:
     - `qwzOrder` defaults `false` matching Android setup order.
     - `kStaFlagsDefault` vs Boot 85B `0x1f3f`, `l6rxsel` -> `rxLayout` pairing,
       `level8Selection()` guard, `l7Probe` `l7file=0`, and `0x014fbff9`/`0x4d8`.
     - `q6peek`, `rxdmaDiag`, `q6dump`, `fwlog`, `dpFull23` all default to `0`.

Supports `--selftest`, `--check`, `--dump`, and `--out` (refuses paths inside git
repo with exit code 2). Zero adb, zero flashing, zero PII.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import shutil
import subprocess
import sys
from typing import Any

ROOT = pathlib.Path(__file__).resolve().parents[3]
DEFAULT_DUMP = ROOT.parent / "muyu-private-dump"
WIFI_DIR = ROOT / "drivers/soc/wifi/PianoWifi"


def is_inside_repo(path: pathlib.Path, repo_root: pathlib.Path = ROOT) -> bool:
    """Return True if path resolves inside the git repository root."""
    try:
        path.resolve().relative_to(repo_root.resolve())
        return True
    except ValueError:
        return False


def verify_pmk_default_and_l1_safety() -> dict[str, Any]:
    """Verify PMK8550 sleep clock default-on in Level 2+ and read-only Level 1."""
    survey_txt = (WIFI_DIR / "WifiSurvey.h").read_text()
    assert "inline bool pmk8550SleepClkConfigured(" in survey_txt
    assert 'out.why = "already configured";' in survey_txt

    writes_m = re.search(r"kPmk8550SleepClkWrites\[5\]\s*=\s*\{(?P<body>.*?)\};", survey_txt, re.S)
    assert writes_m, "kPmk8550SleepClkWrites[5] missing"
    pairs = [(int(a, 16), int(b, 16)) for a, b in re.findall(r"\{\s*0x([0-9a-fA-F]+)u?\s*,\s*0x([0-9a-fA-F]+)u?\s*\}", writes_m.group("body"))]
    assert pairs == [(0x41, 0x00), (0x42, 0x05), (0x40, 0x01), (0x44, 0x02), (0x46, 0x80)]

    cpp_txt = (WIFI_DIR / "PianoWifi.cpp").read_text()
    assert 'bootArg("piano-wifi-pmk-sleep-clk", 1) != 0 ? 1u : 0u;' in cpp_txt

    # Level 1 reportPmic() must remain strictly read-only (no configurePmk8550SleepClk).
    rpm_m = re.search(r"void reportPmic\(\)\n\{(?P<body>.*?)\n\}\n\n// Configure PMK8550", cpp_txt, re.S)
    assert rpm_m, "reportPmic() boundary changed"
    assert "configurePmk8550SleepClk" not in rpm_m.group("body")
    assert "void ensurePmk8550SleepClk(const char *stageName)" in cpp_txt

    # Both runCalPass() and runPass() must call ensurePmk8550SleepClk before powerUp while locked.
    cal_m = re.search(r"bool PianoWifi::runCalPass\(.*?\n(?P<body>.*?)\n\}", cpp_txt, re.S)
    pass_m = re.search(r"int PianoWifi::runPass\(.*?\n(?P<body>.*?)\n\}", cpp_txt, re.S)
    assert cal_m and pass_m
    assert re.search(r'ensurePmk8550SleepClk\("cal"\);\s+rc = powerUp\(', cal_m.group("body"))
    assert re.search(r'ensurePmk8550SleepClk\("level 2"\);\s+rc = powerUp\(', pass_m.group("body"))

    # Debug knobs must stay default-OFF.
    off_defaults = {
        "q6dump": 'bootArg("piano-wifi-q6dump", 0);',
        "rxdmaDiag": 'bootArg("piano-wifi-rxdmadiag", 0);',
        "q6peek": 'bootArg("piano-wifi-q6peek", 0);',
        "dpFull23": 'bootArg("piano-wifi-dp-full23", 0) == 1 ? 1u : 0u;',
        "fwlog": 'bootArg("piano-wifi-fwlog", 0);',
    }
    for k, pat in off_defaults.items():
        assert pat in cpp_txt, f"Expected default-OFF {k}: {pat}"

    return {"pmk_default": 1, "writes": 5, "l1_readonly": True, "debug_defaults_off": sorted(off_defaults)}


def parse_l7_word_constants() -> dict[str, int]:
    """Parse exact WMI command struct word counts from WifiHw.h."""
    hw_txt = (WIFI_DIR / "WifiHw.h").read_text()
    names = [
        "kWmiVdevStartWords",
        "kWmiChannelWords",
        "kWmiVdevUpWords",
        "kWmiVdevNssChainParamsWords",
        "kWmiReorderQueueSetupWords",
        "kWmiPeerAssocWords",
        "kWmiVhtRateSetWords",
        "kWmiInstallKeyWords",
        "kWmiMgmtTxWords",
    ]
    out: dict[str, int] = {}
    for n in names:
        m = re.search(rf"constexpr\s+uint32_t\s+{n}\s*=\s*(\d+)u?", hw_txt)
        if not m:
            # also handle chained declarations: constexpr uint32_t a = 61, b = 5;
            m = re.search(rf"\b{n}\s*=\s*(\d+)\b", hw_txt)
        assert m, f"Missing {n} in WifiHw.h"
        out[n] = int(m.group(1))
    return out


def compute_local_tlv_bytes(w: dict[str, int]) -> dict[str, int]:
    """Return local TLV payload lengths (excluding 4 B WMI command header)."""
    return {
        "0x6001": (4 + 4 * 4) + (4 + 4 + 4),
        "0x6004": 4 + 5 * 4,
        "0x6013": 4 + w["kWmiReorderQueueSetupWords"] * 4,
        "0x5021": 4 + w["kWmiVdevNssChainParamsWords"] * 4,
        "0x5019": 4 + 4 * 4,
        "0x5003": (4 + w["kWmiVdevStartWords"] * 4) + (4 + w["kWmiChannelWords"] * 4) + 4 + 12 + 4,
        "0x7008_auth30": (4 + w["kWmiMgmtTxWords"] * 4) + (4 + 32) + (4 + 2 * 4),
        "0x7008_assoc": (4 + w["kWmiMgmtTxWords"] * 4) + (4 + 64) + (4 + 2 * 4),
        "0x5009_ccmp": (4 + w["kWmiInstallKeyWords"] * 4) + (4 + 16),
        "0x5005_vdev_up": 4 + w["kWmiVdevUpWords"] * 4,
        "0x6005_peer_assoc_fixed": 4 + w["kWmiPeerAssocWords"] * 4,
    }


def parse_kprobe_cold_init_l7(path: pathlib.Path) -> dict[str, list[int]]:
    """Extract sorted distinct WMI TLV payload lengths per L7 cmd from kprobe_cold_init.txt."""
    txt = path.read_text(errors="replace")
    cmds: dict[str, set[int]] = {}
    for m in re.finditer(r"len=(\d+)\s+cmd=0x([0-9a-fA-F]+)\s+fn=", txt):
        ln, cid = int(m.group(1)), f"0x{int(m.group(2), 16):04x}"
        cmds.setdefault(cid, set()).add(ln)
    return {k: sorted(v) for k, v in sorted(cmds.items())}


def inspect_stock_ko_vdev_up_peer_assoc(ko_path: pathlib.Path) -> dict[str, Any]:
    """Disassemble send_vdev_up_cmd_tlv and send_peer_assoc_cmd_tlv TLV sizes from stock .ko."""
    objdump = shutil.which("objdump") or "/usr/bin/objdump"
    vup = subprocess.check_output(
        [objdump, "-d", "--disassemble-symbols=send_vdev_up_cmd_tlv", str(ko_path)],
        text=True,
        errors="replace",
    )
    assert "mov\tw1, #0x28" in vup and "mov\tw9, #0x24" in vup and "movk\tw9, #0x5c, lsl #16" in vup

    passoc = subprocess.check_output(
        [objdump, "-d", "--disassemble-symbols=send_peer_assoc_cmd_tlv", str(ko_path)],
        text=True,
        errors="replace",
    )
    assert "mov\tw8, #0xf8" in passoc and "movk\tw8, #0x65, lsl #16" in passoc
    return {
        "vdev_up_alloc_bytes": 40,
        "vdev_up_tlv_body_bytes": 36,
        "vdev_up_tag": "0x005c",
        "peer_assoc_fixed_body_bytes": 248,
        "peer_assoc_fixed_tlv_bytes": 252,
        "peer_assoc_tag": "0x0065",
    }


def verify_l7_join_path(dump_root: pathlib.Path) -> dict[str, Any]:
    """Verify Level 7 ordering, TLV lengths, RxLayout pairing, and target probe separation."""
    words = parse_l7_word_constants()
    local_bytes = compute_local_tlv_bytes(words)
    kprobe_path = dump_root / "android-baseline-20261213/kprobe_cold_init.txt"
    stock = parse_kprobe_cold_init_l7(kprobe_path)

    exact_checks = [
        ("0x6001", local_bytes["0x6001"], 32),
        ("0x6004", local_bytes["0x6004"], 24),
        ("0x6013", local_bytes["0x6013"], 40),
        ("0x5021", local_bytes["0x5021"], 76),
        ("0x5019", local_bytes["0x5019"], 20),
        ("0x5003", local_bytes["0x5003"], 180),
        ("0x7008_auth", local_bytes["0x7008_auth30"], 92),
        ("0x7008_assoc", local_bytes["0x7008_assoc"], 124),
    ]
    for cid, loc, want in exact_checks:
        base_cid = cid.split("_")[0]
        assert loc == want and want in stock[base_cid], f"Mismatch on {cid}: local={loc} stock={stock.get(base_cid)}"
    assert local_bytes["0x5009_ccmp"] == 124

    ko_path = dump_root / "os4040/modules/wifi-ref/qca_cld3_kiwi_v2.ko"
    assert ko_path.exists(), f"Missing {ko_path}"
    ko_info = inspect_stock_ko_vdev_up_peer_assoc(ko_path)
    assert local_bytes["0x5005_vdev_up"] == 36 and stock["0x5005"] == [40]
    assert local_bytes["0x6005_peer_assoc_fixed"] == 248 and stock["0x6005"] == [428]

    sta_txt = (WIFI_DIR / "WifiSta.h").read_text()
    assert "bool qwzOrder = false;" in sta_txt
    assert "constexpr uint32_t kStaFlagsDefault = kStaFlagParams | kStaFlagPeerData | kStaFlagPeerMap | kStaFlagPrefer5 |" in sta_txt

    cpp_txt = (WIFI_DIR / "PianoWifi.cpp").read_text()
    assert cpp_txt.count("rxLayoutForSelectionMode(HttRxSelMode(gArgs.l6rxsel))") == 2
    assert "if (gArgs.l7Probe) gArgs.l7file = 0;" in cpp_txt
    assert "const bool asserted = d2 == 0x014fbff9u && d3 == 0x4d8u;" in cpp_txt
    assert "gL8.selectionSent = !(gArgs.l8 & kL8RxSelection) || gL8.selections >= gLink.options.httRadios();" in cpp_txt

    return {
        "word_constants": words,
        "local_tlv_bytes": local_bytes,
        "exact_matches": [c[0] for c in exact_checks] + ["0x5009_ccmp"],
        "trailing_word_diffs": {
            "0x5005_vdev_up": {"local": 36, "stock": 40, **ko_info},
            "0x6005_peer_assoc_fixed": {"local": 248, "stock_fixed": 252, "stock_total": 428},
        },
        "handoff": {"qwz_order_default": False, "l6rxsel_pairing": 2, "pre_tx_sentinel": "0x014fbff9/0x4d8"},
    }


def run_selftest() -> None:
    """Self-test repo-path refusal guard and local TLV arithmetic."""
    assert is_inside_repo(ROOT / "docs/should-fail.json") is True
    assert is_inside_repo(DEFAULT_DUMP / "l7-join-audit.json") is False
    w = parse_l7_word_constants()
    b = compute_local_tlv_bytes(w)
    assert b["0x5003"] == 180 and b["0x5005_vdev_up"] == 36 and b["0x6005_peer_assoc_fixed"] == 248


def parse_args(argv: list[str]) -> argparse.Namespace:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dump", type=pathlib.Path, default=DEFAULT_DUMP, help="Private dump root")
    ap.add_argument("--selftest", action="store_true", help="Run unit self-tests")
    ap.add_argument("--check", action="store_true", help="Verify PMK default + Level 7 join path")
    ap.add_argument("--out", type=pathlib.Path, default=None, help="Output JSON outside git repo")
    return ap.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(sys.argv[1:] if argv is None else argv)
    if args.out is not None and is_inside_repo(args.out):
        print(f"ERROR: refusing to write output inside git repo: {args.out}", file=sys.stderr)
        return 2

    if args.selftest:
        run_selftest()

    report: dict[str, Any] = {}
    if args.check or not args.selftest:
        report["pmk_sleep_clk"] = verify_pmk_default_and_l1_safety()
        report["l7_join_path"] = verify_l7_join_path(args.dump)

    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps(report, indent=2) + "\n")

    if args.selftest and args.check and report:
        print(
            "PASS: pmk_default=%d l1_ro=%s l7_exact=%d diffs=%s"
            % (
                report["pmk_sleep_clk"]["pmk_default"],
                report["pmk_sleep_clk"]["l1_readonly"],
                len(report["l7_join_path"]["exact_matches"]),
                sorted(report["l7_join_path"]["trailing_word_diffs"]),
            )
        )
    elif args.selftest and not report:
        print("PASS: selftest")
    elif report:
        print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
