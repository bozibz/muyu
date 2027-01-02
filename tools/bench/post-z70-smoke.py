#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Post-Z70 live-tablet regression orchestrator and grader for muyu (SM8635).

Sequences and grades all 6 post-Z70 regression gates with full offline
`--dry-run` / `--plan` / `--mock-results` support:

  1. Video Z67h sanity (`piano-video-coherent=0` vs `=1` A/B check,
     zero `HFI_CMD_DRAIN` mid-GOP, zero dropped frames)
  2. Audio Z67h sanity (`ArSeqErrLocal` count == 0, primeAnchor skew check)
  3. Metal 362-case conformance suite (`metal-conformance` pass/fail parser)
  4. UniXNU-Bench GPU/Mem delta comparison against saved Z67b baseline
  5. Real-finger 120 Hz drag regression check (`tools/bench/finger_drag.py` contract)
  6. Post-sleep BLE HID interval check (133 Hz / 7.5 ms vs 33 Hz / 30 ms)
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
from pathlib import Path
import re
import shlex
import subprocess
import sys
from typing import Any

SCHEMA_VERSION = 1
DEFAULT_REPO_ROOT = Path(__file__).resolve().parents[2]
FINGER_DRAG_SCRIPT = "tools/bench/finger_drag.py"

ALL_STEPS: tuple[str, ...] = (
    "video_z67h",
    "audio_z67h",
    "metal_conformance",
    "unixnu_bench_delta",
    "finger_drag_120hz",
    "ble_hid_post_sleep",
)

# Saved Z67b reference baseline for UniXNU-Bench GPU/Mem comparisons.
DEFAULT_Z67B_BASELINE: dict[str, Any] = {
    "baseline_id": "Z67b",
    "metrics": {
        "gpu_compute_gflops": {"value": 980.0, "higher_is_better": True, "unit": "GFLOPS"},
        "gpu_fill_mpix_s": {"value": 4200.0, "higher_is_better": True, "unit": "MPix/s"},
        "mem_copy_gbps": {"value": 32.5, "higher_is_better": True, "unit": "GB/s"},
        "mem_read_gbps": {"value": 36.0, "higher_is_better": True, "unit": "GB/s"},
        "mem_write_gbps": {"value": 28.0, "higher_is_better": True, "unit": "GB/s"},
        "mem_latency_ns": {"value": 88.0, "higher_is_better": False, "unit": "ns"},
    },
}

DEFAULT_THRESHOLDS: dict[str, Any] = {
    "audio_prime_anchor_skew_pass_us": 500.0,
    "audio_prime_anchor_skew_warn_us": 2000.0,
    "audio_xruns_warn_max": 2,
    "metal_expected_cases": 362,
    "bench_warn_regression_pct": 2.0,
    "bench_fail_regression_pct": 5.0,
    "finger_drag_pass_ratio": 0.95,
    "finger_drag_warn_ratio": 0.90,
    "finger_drag_gaps_pass_max": 2,
    "finger_drag_gaps_warn_max": 6,
    "finger_drag_p95_pass_ms": 25.0,
    "finger_drag_p95_warn_ms": 35.0,
    "ble_hid_interval_pass_ms": 8.75,    # ~7.5 ms (133 Hz) target
    "ble_hid_interval_warn_ms": 15.0,    # > 15 ms (e.g. 30 ms / 33 Hz) is FAIL
    "ble_hid_rate_pass_hz": 115.0,
    "ble_hid_rate_warn_hz": 66.0,
}

VERDICT_ORDER = {"PASS": 0, "PLANNED": 0, "WARN": 1, "FAIL": 2}


# ---------------------------------------------------------------------------
# Dry-run / execution plan generator
# ---------------------------------------------------------------------------

def build_execution_plan(
    *,
    host: str,
    user: str,
    steps: list[str],
    finger_drag_dir: str = "/tmp/muyu-finger-drag-cap",
    baseline_path: str | None = None,
) -> list[dict[str, Any]]:
    """Build the ordered live-tablet regression execution plan (no side effects)."""
    ssh_target = f"{user}@{host}"
    q_dir = shlex.quote(finger_drag_dir)
    specs: dict[str, dict[str, Any]] = {
        "video_z67h": {
            "id": 1,
            "step": "video_z67h",
            "title": "Video Z67h sanity (piano-video-coherent=0 vs =1 A/B)",
            "commands": [
                f"ssh {ssh_target} 'nvram boot-args | grep -o \"piano-video-coherent=[01]\" || echo default'",
                f"ssh {ssh_target} '/usr/local/bin/video-vt-bench --ab-coherent --check-drain --json'",
            ],
            "pass_criteria": [
                "coherent=0 and coherent=1 both report HFI_CMD_DRAIN mid-GOP == 0",
                "dropped_frames == 0 and hash_mismatches == 0 on both A/B arms",
            ],
        },
        "audio_z67h": {
            "id": 2,
            "step": "audio_z67h",
            "title": "Audio Z67h sanity (ArSeqErrLocal == 0, primeAnchor skew)",
            "commands": [
                f"ssh {ssh_target} 'ioreg -r -c MuyuAudioBackend -d 2 && log show --last 2m --predicate \"eventMessage CONTAINS \\\"ArSeqErrLocal\\\" OR eventMessage CONTAINS \\\"primeAnchor\\\"\"'",
            ],
            "pass_criteria": [
                "ArSeqErrLocal == 0",
                "primeAnchor skew <= 500 us (WARN <= 2000 us, FAIL > 2000 us)",
            ],
        },
        "metal_conformance": {
            "id": 3,
            "step": "metal_conformance",
            "title": "Metal 362-case conformance suite",
            "commands": [
                f"ssh {ssh_target} '/usr/local/bin/metal-conformance --suite all --expected 362'",
            ],
            "pass_criteria": [
                "362/362 cases passed, 0 failed, 0 skipped",
            ],
        },
        "unixnu_bench_delta": {
            "id": 4,
            "step": "unixnu_bench_delta",
            "title": "UniXNU-Bench GPU/Mem delta vs Z67b baseline",
            "commands": [
                f"ssh {ssh_target} '/usr/local/bin/UniXNU-Bench --gpu --mem --json'",
            ],
            "baseline": baseline_path or "built-in:Z67b",
            "pass_criteria": [
                "No GPU or Memory metric regresses > 2.0% vs Z67b baseline (WARN <= 5.0%, FAIL > 5.0%)",
            ],
        },
        "finger_drag_120hz": {
            "id": 5,
            "step": "finger_drag_120hz",
            "title": "Real-finger 120 Hz drag regression check",
            "commands": [
                f"python3 {FINGER_DRAG_SCRIPT} {q_dir} --hz 120 --json",
            ],
            "contract": FINGER_DRAG_SCRIPT,
            "pass_criteria": [
                "stages.present.rate >= 114.0/s (95% of 120 Hz) and stages.latch.rate >= 114.0/s",
                "gaps_over_1_5T <= 2 and latency_ms.irq_latch_est.p95 <= 25.0 ms",
            ],
        },
        "ble_hid_post_sleep": {
            "id": 6,
            "step": "ble_hid_post_sleep",
            "title": "Post-sleep BLE HID interval check (133 Hz / 7.5 ms vs 33 Hz / 30 ms)",
            "commands": [
                f"ssh {ssh_target} 'pmset sleepnow && sleep 10 && ioreg -r -c Sm8750Bluetooth -d 3 | grep -E \"connInterval|reportRate\"'",
            ],
            "pass_criteria": [
                "Post-sleep BLE HID conn_interval_ms <= 8.75 ms (~7.5 ms / 133 Hz)",
                "FAIL if degraded to > 15.0 ms (e.g. 30.0 ms / 33 Hz)",
            ],
        },
    }
    return [specs[s] for s in steps]


# ---------------------------------------------------------------------------
# Parsers & per-step graders
# ---------------------------------------------------------------------------

def parse_metal_conformance_output(text: str) -> dict[str, Any]:
    """Parse stdout from `metal-conformance` into structured pass/fail/skip counts."""
    passed = 0
    failed = 0
    skipped = 0
    failed_cases: list[str] = []

    for line in text.splitlines():
        s = line.strip()
        if not s:
            continue
        m_pass = re.match(r"^(?:\[\s*PASS\s*\]|PASS[:\s])\s*(.+)$", s, re.I)
        if m_pass:
            passed += 1
            continue
        m_fail = re.match(r"^(?:\[\s*FAIL\s*\]|FAIL[:\s])\s*(.+)$", s, re.I)
        if m_fail:
            failed += 1
            failed_cases.append(m_fail.group(1).strip())
            continue
        m_skip = re.match(r"^(?:\[\s*SKIP(?:PED)?\s*\]|SKIP(?:PED)?[:\s])\s*(.+)$", s, re.I)
        if m_skip:
            skipped += 1
            continue

    # Fall back to summary line if per-case lines were not emitted
    if passed == 0 and failed == 0 and skipped == 0:
        m_frac = re.search(r"(\d+)\s*/\s*(\d+)\s+passed", text, re.I)
        if m_frac:
            passed = int(m_frac.group(1))
            total = int(m_frac.group(2))
            m_sk = re.search(r"skipped\s*[:=]?\s*(\d+)", text, re.I)
            skipped = int(m_sk.group(1)) if m_sk else 0
            m_fl = re.search(r"failed\s*[:=]?\s*(\d+)", text, re.I)
            failed = int(m_fl.group(1)) if m_fl else max(0, total - passed - skipped)
        else:
            m_p = re.search(r"passed\s*[:=]\s*(\d+)", text, re.I)
            m_f = re.search(r"failed\s*[:=]\s*(\d+)", text, re.I)
            m_s = re.search(r"skipped\s*[:=]\s*(\d+)", text, re.I)
            if m_p:
                passed = int(m_p.group(1))
            if m_f:
                failed = int(m_f.group(1))
            if m_s:
                skipped = int(m_s.group(1))

    return {
        "passed": passed,
        "failed": failed,
        "skipped": skipped,
        "total": passed + failed + skipped,
        "failed_cases": failed_cases,
    }


def grade_video_z67h(data: dict[str, Any]) -> dict[str, Any]:
    """Grade Video Z67h A/B (coherent=0 vs coherent=1), drain & drop counters."""
    reasons: list[str] = []
    verdict = "PASS"

    arms = {
        "coherent_0": data.get("coherent_0"),
        "coherent_1": data.get("coherent_1"),
    }
    present_arms = {k: v for k, v in arms.items() if isinstance(v, dict)}
    if not present_arms:
        return {
            "step": "video_z67h",
            "verdict": "FAIL",
            "reasons": ["missing both coherent_0 and coherent_1 measurements"],
            "metrics": {},
        }

    arm_summary: dict[str, Any] = {}
    for arm_name, arm in present_arms.items():
        drain = int(arm.get("hfi_cmd_drain_mid_gop", 0))
        drops = int(arm.get("dropped_frames", 0))
        hash_err = int(arm.get("hash_mismatches", 0))
        decode_fps = arm.get("decode_fps")
        arm_summary[arm_name] = {
            "hfi_cmd_drain_mid_gop": drain,
            "dropped_frames": drops,
            "hash_mismatches": hash_err,
            "decode_fps": decode_fps,
        }
        if drain > 0:
            verdict = "FAIL"
            reasons.append(f"{arm_name}: HFI_CMD_DRAIN mid-GOP={drain} (must be 0)")
        if drops > 0:
            verdict = "FAIL"
            reasons.append(f"{arm_name}: dropped_frames={drops} (must be 0)")
        if hash_err > 0:
            verdict = "FAIL"
            reasons.append(f"{arm_name}: hash_mismatches={hash_err} (must be 0)")

    if len(present_arms) < 2 and verdict == "PASS":
        verdict = "WARN"
        missing_arm = "coherent_1" if "coherent_0" in present_arms else "coherent_0"
        reasons.append(f"incomplete A/B check: {missing_arm} arm not measured")

    fps_delta_pct = None
    if "coherent_0" in present_arms and "coherent_1" in present_arms:
        f0 = present_arms["coherent_0"].get("decode_fps")
        f1 = present_arms["coherent_1"].get("decode_fps")
        if isinstance(f0, (int, float)) and isinstance(f1, (int, float)) and f0 > 0:
            fps_delta_pct = round((f1 - f0) / f0 * 100.0, 2)

    return {
        "step": "video_z67h",
        "verdict": verdict,
        "reasons": reasons or ["A/B coherent=0/1 passed with 0 mid-GOP drains and 0 dropped frames"],
        "metrics": {
            "arms": arm_summary,
            "coherent_1_vs_0_fps_delta_pct": fps_delta_pct,
        },
    }


def grade_audio_z67h(data: dict[str, Any], thresholds: dict[str, Any] = DEFAULT_THRESHOLDS) -> dict[str, Any]:
    """Grade Audio Z67h: ArSeqErrLocal == 0 and primeAnchor skew bounds."""
    reasons: list[str] = []
    verdict = "PASS"

    err_local = int(data.get("ar_seq_err_local", -1))
    skew_us = data.get("prime_anchor_skew_us")
    xruns = int(data.get("xruns", 0))

    if err_local < 0:
        verdict = "FAIL"
        reasons.append("missing ar_seq_err_local count")
    elif err_local > 0:
        verdict = "FAIL"
        reasons.append(f"ArSeqErrLocal={err_local} (must be 0)")

    if skew_us is None:
        if verdict != "FAIL":
            verdict = "WARN"
        reasons.append("prime_anchor_skew_us not reported")
    else:
        abs_skew = abs(float(skew_us))
        if abs_skew > thresholds["audio_prime_anchor_skew_warn_us"]:
            verdict = "FAIL"
            reasons.append(
                f"primeAnchor skew {abs_skew:.1f} us > {thresholds['audio_prime_anchor_skew_warn_us']:.1f} us limit"
            )
        elif abs_skew > thresholds["audio_prime_anchor_skew_pass_us"]:
            if verdict != "FAIL":
                verdict = "WARN"
            reasons.append(
                f"primeAnchor skew {abs_skew:.1f} us exceeds {thresholds['audio_prime_anchor_skew_pass_us']:.1f} us target"
            )

    if xruns > thresholds["audio_xruns_warn_max"]:
        verdict = "FAIL"
        reasons.append(f"audio xruns={xruns} > {thresholds['audio_xruns_warn_max']}")
    elif xruns > 0:
        if verdict != "FAIL":
            verdict = "WARN"
        reasons.append(f"audio xruns={xruns} (warn threshold <= {thresholds['audio_xruns_warn_max']})")

    return {
        "step": "audio_z67h",
        "verdict": verdict,
        "reasons": reasons or [f"ArSeqErrLocal=0, primeAnchor skew={skew_us} us, xruns={xruns}"],
        "metrics": {
            "ar_seq_err_local": err_local,
            "prime_anchor_skew_us": skew_us,
            "xruns": xruns,
        },
    }


def grade_metal_conformance(data: dict[str, Any], thresholds: dict[str, Any] = DEFAULT_THRESHOLDS) -> dict[str, Any]:
    """Grade Metal 362-case conformance suite (accepts raw stdout or structured counts)."""
    if isinstance(data.get("raw_output"), str):
        parsed = parse_metal_conformance_output(data["raw_output"])
    else:
        passed = int(data.get("passed", 0))
        failed = int(data.get("failed", 0))
        skipped = int(data.get("skipped", 0))
        parsed = {
            "passed": passed,
            "failed": failed,
            "skipped": skipped,
            "total": int(data.get("total", passed + failed + skipped)),
            "failed_cases": list(data.get("failed_cases", [])),
        }

    expected = int(thresholds["metal_expected_cases"])
    reasons: list[str] = []
    verdict = "PASS"

    if parsed["failed"] > 0:
        verdict = "FAIL"
        reasons.append(f"{parsed['failed']} Metal conformance case(s) failed")
    elif parsed["total"] == 0:
        verdict = "FAIL"
        reasons.append("0 Metal conformance cases parsed")
    elif parsed["skipped"] > 0:
        verdict = "WARN"
        reasons.append(f"{parsed['skipped']} case(s) skipped ({parsed['passed']}/{expected} passed)")
    elif parsed["passed"] < expected:
        verdict = "WARN"
        reasons.append(f"only {parsed['passed']}/{expected} cases executed (0 failed)")

    return {
        "step": "metal_conformance",
        "verdict": verdict,
        "reasons": reasons or [f"{parsed['passed']}/{expected} Metal conformance cases passed"],
        "metrics": {**parsed, "expected": expected},
    }


def grade_unixnu_bench_delta(
    data: dict[str, Any],
    baseline: dict[str, Any] = DEFAULT_Z67B_BASELINE,
    thresholds: dict[str, Any] = DEFAULT_THRESHOLDS,
) -> dict[str, Any]:
    """Compare candidate UniXNU-Bench GPU/Mem results against Z67b baseline."""
    base_metrics = baseline.get("metrics", {})
    cand_metrics = data.get("metrics", data)
    deltas: dict[str, Any] = {}
    reasons: list[str] = []
    verdict = "PASS"
    compared = 0

    for name, spec in base_metrics.items():
        if name not in cand_metrics or cand_metrics[name] is None:
            continue
        base_val = float(spec["value"])
        cand_val = float(cand_metrics[name])
        higher_better = bool(spec.get("higher_is_better", True))
        if base_val <= 0:
            continue
        compared += 1
        raw_delta_pct = (cand_val - base_val) / base_val * 100.0
        # Positive regression_pct means worse than baseline
        regression_pct = -raw_delta_pct if higher_better else raw_delta_pct
        deltas[name] = {
            "baseline": base_val,
            "candidate": cand_val,
            "unit": spec.get("unit", ""),
            "delta_pct": round(raw_delta_pct, 2),
            "regression_pct": round(regression_pct, 2),
        }
        if regression_pct > thresholds["bench_fail_regression_pct"]:
            verdict = "FAIL"
            reasons.append(
                f"{name}: regressed {regression_pct:.2f}% ({cand_val} vs {base_val} {spec.get('unit', '')}, limit {thresholds['bench_fail_regression_pct']}%)"
            )
        elif regression_pct > thresholds["bench_warn_regression_pct"]:
            if verdict != "FAIL":
                verdict = "WARN"
            reasons.append(
                f"{name}: mild regression {regression_pct:.2f}% ({cand_val} vs {base_val} {spec.get('unit', '')})"
            )

    if compared == 0:
        verdict = "FAIL"
        reasons.append("no matching UniXNU-Bench GPU/Mem metrics compared against baseline")

    return {
        "step": "unixnu_bench_delta",
        "verdict": verdict,
        "reasons": reasons or [f"all {compared} GPU/Mem metrics within {thresholds['bench_warn_regression_pct']}% of {baseline.get('baseline_id', 'Z67b')} baseline"],
        "metrics": {
            "baseline_id": baseline.get("baseline_id", "Z67b"),
            "compared_count": compared,
            "deltas": deltas,
        },
    }


def grade_finger_drag_120hz(
    data: dict[str, Any],
    thresholds: dict[str, Any] = DEFAULT_THRESHOLDS,
) -> dict[str, Any]:
    """Grade real-finger 120 Hz drag report (tools/bench/finger_drag.py --json contract)."""
    reasons: list[str] = []
    verdict = "PASS"

    win = data.get("window", {})
    stages = data.get("stages", {})
    lat = data.get("latency_ms", {})
    target_hz = float(win.get("target_hz", 120.0))

    present = stages.get("present")
    latch = stages.get("latch")
    if not isinstance(present, dict) or not isinstance(latch, dict):
        return {
            "step": "finger_drag_120hz",
            "verdict": "FAIL",
            "reasons": ["missing stages.present or stages.latch in finger_drag.py JSON report"],
            "metrics": {},
        }

    present_rate = float(present.get("rate", 0.0))
    latch_rate = float(latch.get("rate", 0.0))
    present_gaps = int(present.get("gaps_over_1_5T", 0))
    latch_gaps = int(latch.get("gaps_over_1_5T", 0))
    max_gaps = max(present_gaps, latch_gaps)
    irq_latch_p95 = (lat.get("irq_latch_est") or {}).get("p95")

    pass_hz = target_hz * thresholds["finger_drag_pass_ratio"]
    warn_hz = target_hz * thresholds["finger_drag_warn_ratio"]

    for label, rate in (("present", present_rate), ("latch", latch_rate)):
        if rate < warn_hz:
            verdict = "FAIL"
            reasons.append(f"{label} rate {rate:.1f}/s < {warn_hz:.1f}/s (90% of {target_hz:g} Hz)")
        elif rate < pass_hz:
            if verdict != "FAIL":
                verdict = "WARN"
            reasons.append(f"{label} rate {rate:.1f}/s < {pass_hz:.1f}/s (95% of {target_hz:g} Hz)")

    if max_gaps > thresholds["finger_drag_gaps_warn_max"]:
        verdict = "FAIL"
        reasons.append(f"gaps_over_1_5T={max_gaps} > {thresholds['finger_drag_gaps_warn_max']}")
    elif max_gaps > thresholds["finger_drag_gaps_pass_max"]:
        if verdict != "FAIL":
            verdict = "WARN"
        reasons.append(f"gaps_over_1_5T={max_gaps} > {thresholds['finger_drag_gaps_pass_max']}")

    if irq_latch_p95 is not None:
        p95 = float(irq_latch_p95)
        if p95 > thresholds["finger_drag_p95_warn_ms"]:
            verdict = "FAIL"
            reasons.append(f"irq_latch_est.p95={p95:.2f} ms > {thresholds['finger_drag_p95_warn_ms']:.1f} ms")
        elif p95 > thresholds["finger_drag_p95_pass_ms"]:
            if verdict != "FAIL":
                verdict = "WARN"
            reasons.append(f"irq_latch_est.p95={p95:.2f} ms > {thresholds['finger_drag_p95_pass_ms']:.1f} ms")

    return {
        "step": "finger_drag_120hz",
        "verdict": verdict,
        "reasons": reasons or [
            f"present={present_rate:.1f}/s, latch={latch_rate:.1f}/s, gaps_over_1_5T={max_gaps}, irq_latch_p95={irq_latch_p95} ms"
        ],
        "metrics": {
            "target_hz": target_hz,
            "present_rate": present_rate,
            "latch_rate": latch_rate,
            "max_gaps_over_1_5T": max_gaps,
            "irq_latch_p95_ms": irq_latch_p95,
            "diagnosis": data.get("diagnosis", ""),
        },
    }


def grade_ble_hid_post_sleep(
    data: dict[str, Any],
    thresholds: dict[str, Any] = DEFAULT_THRESHOLDS,
) -> dict[str, Any]:
    """Grade post-sleep BLE HID interval (133 Hz / 7.5 ms target vs 33 Hz / 30 ms regression)."""
    reasons: list[str] = []
    verdict = "PASS"

    interval_ms = data.get("conn_interval_ms")
    rate_hz = data.get("report_rate_hz")
    if interval_ms is None and rate_hz is not None and float(rate_hz) > 0:
        interval_ms = round(1000.0 / float(rate_hz), 2)
    if rate_hz is None and interval_ms is not None and float(interval_ms) > 0:
        rate_hz = round(1000.0 / float(interval_ms), 2)

    if interval_ms is None:
        return {
            "step": "ble_hid_post_sleep",
            "verdict": "FAIL",
            "reasons": ["missing post-sleep conn_interval_ms / report_rate_hz"],
            "metrics": {},
        }

    iv = float(interval_ms)
    hz = float(rate_hz) if rate_hz is not None else round(1000.0 / iv, 2)

    if iv > thresholds["ble_hid_interval_warn_ms"] or hz < thresholds["ble_hid_rate_warn_hz"]:
        verdict = "FAIL"
        reasons.append(
            f"post-sleep BLE HID degraded to {iv:.2f} ms ({hz:.1f} Hz); expected ~7.5 ms (133 Hz)"
        )
    elif iv > thresholds["ble_hid_interval_pass_ms"] or hz < thresholds["ble_hid_rate_pass_hz"]:
        verdict = "WARN"
        reasons.append(
            f"post-sleep BLE HID partial fallback {iv:.2f} ms ({hz:.1f} Hz); target <= {thresholds['ble_hid_interval_pass_ms']} ms"
        )

    return {
        "step": "ble_hid_post_sleep",
        "verdict": verdict,
        "reasons": reasons or [f"post-sleep BLE HID locked at {iv:.2f} ms ({hz:.1f} Hz)"],
        "metrics": {
            "conn_interval_ms": iv,
            "report_rate_hz": hz,
            "pre_sleep_interval_ms": data.get("pre_sleep_interval_ms"),
        },
    }


def evaluate_results(
    results: dict[str, Any],
    *,
    steps: list[str],
    baseline: dict[str, Any] = DEFAULT_Z67B_BASELINE,
    thresholds: dict[str, Any] = DEFAULT_THRESHOLDS,
) -> dict[str, Any]:
    """Grade all requested post-Z70 smoke steps and produce an aggregate verdict."""
    graded: list[dict[str, Any]] = []
    graders = {
        "video_z67h": lambda d: grade_video_z67h(d),
        "audio_z67h": lambda d: grade_audio_z67h(d, thresholds),
        "metal_conformance": lambda d: grade_metal_conformance(d, thresholds),
        "unixnu_bench_delta": lambda d: grade_unixnu_bench_delta(d, baseline, thresholds),
        "finger_drag_120hz": lambda d: grade_finger_drag_120hz(d, thresholds),
        "ble_hid_post_sleep": lambda d: grade_ble_hid_post_sleep(d, thresholds),
    }

    for step in steps:
        payload = results.get(step)
        if payload is None:
            graded.append({
                "step": step,
                "verdict": "FAIL",
                "reasons": [f"no result payload provided for step '{step}'"],
                "metrics": {},
            })
        else:
            graded.append(graders[step](payload))

    overall = "PASS"
    for row in graded:
        if VERDICT_ORDER[row["verdict"]] > VERDICT_ORDER[overall]:
            overall = row["verdict"]

    counts = {
        "pass": sum(1 for r in graded if r["verdict"] == "PASS"),
        "warn": sum(1 for r in graded if r["verdict"] == "WARN"),
        "fail": sum(1 for r in graded if r["verdict"] == "FAIL"),
    }
    return {
        "schema_version": SCHEMA_VERSION,
        "suite": "post-z70-smoke",
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "overall_verdict": overall,
        "summary": counts,
        "steps": graded,
    }


def render_markdown(report: dict[str, Any]) -> str:
    """Render either a dry-run plan or a graded regression report to Markdown."""
    lines = [
        "# Post-Z70 Live-Tablet Regression Report",
        "",
        f"- **Generated (UTC)**: `{report['generated_at']}`",
        f"- **Overall Verdict**: `{report['overall_verdict']}`",
    ]
    if "plan" in report:
        lines.append("- **Mode**: `dry-run / plan` (zero device commands executed)")
        lines.append("")
        lines.append("| # | Step | Title | Commands |")
        lines.append("|---:|---|---|---|")
        for item in report["plan"]:
            cmds = "<br>".join(f"`{c}`" for c in item["commands"])
            lines.append(f"| {item['id']} | `{item['step']}` | {item['title']} | {cmds} |")
        lines.append("")
        return "\n".join(lines)

    s = report["summary"]
    lines.append(f"- **Counts**: `{s['pass']}` PASS / `{s['warn']}` WARN / `{s['fail']}` FAIL")
    lines.append("")
    lines.append("| Step | Verdict | Details |")
    lines.append("|---|---|---|")
    for row in report["steps"]:
        detail = "; ".join(row["reasons"])
        lines.append(f"| `{row['step']}` | `{row['verdict']}` | {detail} |")
    lines.append("")
    return "\n".join(lines)


def invoke_finger_drag_offline(capture_dir: Path, hz: float = 120.0) -> dict[str, Any]:
    """Invoke tools/bench/finger_drag.py --json on an offline capture directory."""
    script = DEFAULT_REPO_ROOT / FINGER_DRAG_SCRIPT
    if not script.is_file():
        raise FileNotFoundError(f"finger_drag script not found at {script}")
    proc = subprocess.run(
        [sys.executable, "-B", str(script), str(capture_dir), "--hz", str(hz), "--json"],
        capture_output=True,
        text=True,
        check=True,
    )
    return json.loads(proc.stdout)


def _parse_steps(raw: str | None) -> list[str]:
    if not raw:
        return list(ALL_STEPS)
    chosen = [s.strip() for s in raw.split(",") if s.strip()]
    unknown = [s for s in chosen if s not in ALL_STEPS]
    if unknown:
        raise ValueError(f"Unknown smoke step(s): {', '.join(unknown)}; valid: {', '.join(ALL_STEPS)}")
    return chosen


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Post-Z70 6-gate regression orchestrator and grader for muyu (SM8635)."
    )
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--dry-run", action="store_true", help="Generate execution plan without touching any device")
    mode.add_argument("--plan", action="store_true", help="Alias for --dry-run")
    mode.add_argument("--mock-results", type=Path, default=None, help="Grade offline JSON results bundle")

    parser.add_argument("--host", default="muyu-tablet.local", help="Target tablet hostname/IP for plan generation")
    parser.add_argument("--user", default="muyu", help="SSH username for plan generation")
    parser.add_argument("--steps", default=None, help=f"Comma-separated subset of: {','.join(ALL_STEPS)}")
    parser.add_argument("--baseline", type=Path, default=None, help="Optional Z67b UniXNU-Bench baseline JSON")
    parser.add_argument("--finger-drag-dir", type=Path, default=None, help="Optional offline finger_drag capture directory")
    parser.add_argument("--strict-warn", action="store_true", help="Return exit code 2 when overall verdict is WARN")
    parser.add_argument("--out", type=Path, default=None, help="Write JSON report to path")
    parser.add_argument("--md", type=Path, default=None, help="Write Markdown report to path")
    args = parser.parse_args(argv)

    try:
        steps = _parse_steps(args.steps)
    except ValueError as exc:
        print(f"post-z70-smoke: {exc}", file=sys.stderr)
        return 2

    baseline = DEFAULT_Z67B_BASELINE
    if args.baseline:
        baseline = json.loads(args.baseline.read_text(encoding="utf-8"))

    if args.dry_run or args.plan or (args.mock_results is None and args.finger_drag_dir is None):
        plan = build_execution_plan(
            host=args.host,
            user=args.user,
            steps=steps,
            finger_drag_dir=str(args.finger_drag_dir or "/tmp/muyu-finger-drag-cap"),
            baseline_path=str(args.baseline) if args.baseline else None,
        )
        report: dict[str, Any] = {
            "schema_version": SCHEMA_VERSION,
            "suite": "post-z70-smoke",
            "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
            "overall_verdict": "PLANNED",
            "host": args.host,
            "user": args.user,
            "plan": plan,
        }
        exit_code = 0
    else:
        results: dict[str, Any] = {}
        if args.mock_results:
            results = json.loads(args.mock_results.read_text(encoding="utf-8"))
        if args.finger_drag_dir and "finger_drag_120hz" in steps and "finger_drag_120hz" not in results:
            results["finger_drag_120hz"] = invoke_finger_drag_offline(args.finger_drag_dir)
        report = evaluate_results(results, steps=steps, baseline=baseline)
        if report["overall_verdict"] == "FAIL":
            exit_code = 1
        elif report["overall_verdict"] == "WARN" and args.strict_warn:
            exit_code = 2
        else:
            exit_code = 0

    json_text = json.dumps(report, ensure_ascii=False, indent=2) + "\n"
    md_text = render_markdown(report)
    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json_text, encoding="utf-8")
    if args.md:
        args.md.parent.mkdir(parents=True, exist_ok=True)
        args.md.write_text(md_text, encoding="utf-8")
    if not args.out and not args.md:
        sys.stdout.write(json_text)
    return exit_code


if __name__ == "__main__":
    sys.exit(main())
