#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Automated performance and power promotion gate for muyu (Xiaomi Pad 7 Pro)."""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import json
import math
from pathlib import Path
import re
import sys
from typing import Any

SCHEMA_VERSION = 1
DEFAULT_REPO_ROOT = Path(__file__).resolve().parents[2]
DEFAULT_HISTORY_DIR = DEFAULT_REPO_ROOT / "docs" / "perf-history"
DEFAULT_BASELINE_PATH = DEFAULT_HISTORY_DIR / "baseline.json"

DEFAULT_FPS_MAX_REGRESSION_PCT = 2.0
DEFAULT_DPU_US_P50_MAX = 30.0
DEFAULT_TIMEBASE_TRAPS_MAX = 0
DEFAULT_SOC_MAX_C_LIMIT = 80.0
DEFAULT_PHASE_WAKE_BUDGETS: dict[int, float] = {
    1: 3500.0,
    2: 300.0,
    3: 100.0,
}
DEFAULT_PHASE_KERNEL_WAKE_BUDGETS: dict[int, float] = {
    2: 200.0,
}
TOTAL_WAKES_SEMANTICS = (
    "Total idle CPU wakeups/s (timer + IPI, including WindowServer fixed ~240/s at 120 Hz). "
    "Legacy alias: idle_wakes_per_s. Pass condition: strictly < phase_wake_budgets_per_s[phase]."
)
KERNEL_WAKES_SEMANTICS = (
    "Kernel-only idle wakeups/s excluding WindowServer fixed display cadence (~240/s at 120 Hz). "
    "Pass condition (Phase 2): <= phase_kernel_wake_budgets_per_s['2'] (200.0 wakes/s)."
)
DEFAULT_L3_OFF_MIN_PCT: dict[str, float] = {
    "E": 50.0,
    "P": 80.0,
    "X": 80.0,
}

# (section, field, target_key, direction, value_kind, unit, audio_placeholder)
SUBSYSTEM_METRIC_SPECS: tuple[tuple[str, str, str, str, str, str, bool], ...] = (
    ("wifi", "tcp_MBps", "wifi_tcp_MBps_min", "min", "number", "MB/s", False),
    ("wifi", "udp_MBps", "wifi_udp_MBps_min", "min", "number", "MB/s", False),
    ("wifi", "rtt_p50_ms", "wifi_rtt_p50_ms_max", "max", "number", "ms", False),
    ("storage", "seq_read_MBps", "storage_seq_read_MBps_min", "min", "number", "MB/s", False),
    ("storage", "seq_write_MBps", "storage_seq_write_MBps_min", "min", "number", "MB/s", False),
    ("storage", "rand4k_read_iops", "storage_rand4k_read_iops_min", "min", "number", "IOPS", False),
    ("storage", "rand4k_write_iops", "storage_rand4k_write_iops_min", "min", "number", "IOPS", False),
    ("usb_ncm", "throughput_MBps", "usb_ncm_MBps_min", "min", "number", "MB/s", False),
    ("bluetooth", "disconnects", "bt_disconnects_max", "max", "int", "count", False),
    ("bluetooth", "timeouts", "bt_timeouts_max", "max", "int", "count", False),
    ("bluetooth", "error_count", "bt_error_count_max", "max", "int", "count", False),
    ("bluetooth", "rssi_dbm", "bt_rssi_dbm_min", "min", "signed_number", "dBm", False),
    ("audio", "audio_xruns", "audio_xruns_max", "max", "int", "count", True),
    ("audio", "audio_underruns", "audio_underruns_max", "max", "int", "count", True),
)

DEPRECATED_SUBSYSTEM_FIELD_RENAMES: dict[tuple[str, str], str] = {
    ("wifi", "tcp_mbps"): "tcp_MBps",
    ("wifi", "udp_mbps"): "udp_MBps",
    ("storage", "seq_read_mbps"): "seq_read_MBps",
    ("storage", "seq_write_mbps"): "seq_write_MBps",
    ("usb_ncm", "throughput_mbps"): "throughput_MBps",
}
DEPRECATED_SUBSYSTEM_TARGET_RENAMES: dict[str, str] = {
    "wifi_tcp_mbps_min": "wifi_tcp_MBps_min",
    "wifi_udp_mbps_min": "wifi_udp_MBps_min",
    "storage_seq_read_mbps_min": "storage_seq_read_MBps_min",
    "storage_seq_write_mbps_min": "storage_seq_write_MBps_min",
    "usb_ncm_mbps_min": "usb_ncm_MBps_min",
}

SUBSYSTEM_SECTIONS: tuple[str, ...] = ("wifi", "storage", "usb_ncm", "bluetooth", "audio")
_SUBSYSTEM_SPEC_BY_SECTION: dict[str, dict[str, str]] = {}
_SUBSYSTEM_TARGET_KINDS: dict[str, str] = {}
for _sec, _fld, _tkey, _dir, _vkind, _unit, _is_audio in SUBSYSTEM_METRIC_SPECS:
    _SUBSYSTEM_SPEC_BY_SECTION.setdefault(_sec, {})[_fld] = _vkind
    _SUBSYSTEM_TARGET_KINDS[_tkey] = _vkind

PERFETTO_HINT = (
    "python3 tools/lab/trace/to_perfetto.py <trace-dir> -o /tmp/muyu-trace.perfetto.json"
)
POWERTOP_HINT = (
    "tools/lab/powertop/muyu-powertop sample --duration 30 --interval 1 --json --output /tmp/muyu-powertop.json"
)


class SchemaError(ValueError):
    """Raised when a baseline or candidate JSON record fails schema validation."""


def _is_number(val: Any) -> bool:
    return isinstance(val, (int, float)) and not isinstance(val, bool) and math.isfinite(float(val))


def _is_int(val: Any) -> bool:
    return isinstance(val, int) and not isinstance(val, bool)


def _validate_metric_value(val: Any, vkind: str, label: str) -> None:
    if vkind == "int":
        if not _is_int(val) or val < 0:
            raise SchemaError(f"{label} must be a non-negative integer, got {val!r}")
    elif vkind == "number":
        if not _is_number(val) or float(val) < 0.0:
            raise SchemaError(f"{label} must be a finite number >= 0, got {val!r}")
    elif vkind == "signed_number":
        if not _is_number(val):
            raise SchemaError(f"{label} must be a finite number, got {val!r}")
    else:
        raise ValueError(f"unknown value kind: {vkind}")


def _resolve_total_wakes(metrics: dict[str, Any], *, kind: str) -> tuple[float, str]:
    """Return (value, source_field) for total_wakes_per_s or legacy alias idle_wakes_per_s."""
    has_total = "total_wakes_per_s" in metrics and metrics["total_wakes_per_s"] is not None
    has_idle = "idle_wakes_per_s" in metrics and metrics["idle_wakes_per_s"] is not None
    if not has_total and not has_idle:
        raise SchemaError(
            f"{kind}: missing required metric 'metrics.total_wakes_per_s' "
            "(or legacy alias 'metrics.idle_wakes_per_s')"
        )
    if has_total:
        val = metrics["total_wakes_per_s"]
        if not _is_number(val):
            raise SchemaError(
                f"{kind}: 'metrics.total_wakes_per_s' must be a finite number, got {val!r}"
            )
        if float(val) < 0.0:
            raise SchemaError(f"{kind}: 'metrics.total_wakes_per_s' must be >= 0")
    if has_idle:
        val = metrics["idle_wakes_per_s"]
        if not _is_number(val):
            raise SchemaError(
                f"{kind}: 'metrics.idle_wakes_per_s' must be a finite number, got {val!r}"
            )
        if float(val) < 0.0:
            raise SchemaError(f"{kind}: 'metrics.idle_wakes_per_s' must be >= 0")
    if has_total and has_idle:
        t_val = float(metrics["total_wakes_per_s"])
        i_val = float(metrics["idle_wakes_per_s"])
        if not math.isclose(t_val, i_val, rel_tol=0.0, abs_tol=1e-9):
            raise SchemaError(
                f"{kind}: 'metrics.total_wakes_per_s' ({t_val!r}) conflicts with "
                f"legacy alias 'metrics.idle_wakes_per_s' ({i_val!r})"
            )
        return t_val, "total_wakes_per_s"
    if has_total:
        return float(metrics["total_wakes_per_s"]), "total_wakes_per_s"
    return float(metrics["idle_wakes_per_s"]), "idle_wakes_per_s"


def validate_record(data: Any, *, kind: str = "candidate") -> dict[str, Any]:
    """Validate a perf-history v1 record (baseline or candidate)."""
    if not isinstance(data, dict):
        raise SchemaError(f"{kind}: root JSON value must be an object")

    ver = data.get("schema_version")
    if not _is_int(ver) or ver != SCHEMA_VERSION:
        raise SchemaError(f"{kind}: schema_version must be integer {SCHEMA_VERSION}, got {ver!r}")

    metrics = data.get("metrics")
    if not isinstance(metrics, dict):
        raise SchemaError(f"{kind}: missing or invalid 'metrics' object")

    required_numeric = (
        "avg_fps",
        "long_frame_pct",
        "dpu_us",
        "soc_max_c",
    )
    for key in required_numeric:
        if key not in metrics:
            raise SchemaError(f"{kind}: missing required metric 'metrics.{key}'")
        if not _is_number(metrics[key]):
            raise SchemaError(f"{kind}: 'metrics.{key}' must be a finite number, got {metrics[key]!r}")

    if float(metrics["avg_fps"]) < 0.0:
        raise SchemaError(f"{kind}: 'metrics.avg_fps' must be >= 0")
    if not (0.0 <= float(metrics["long_frame_pct"]) <= 100.0):
        raise SchemaError(f"{kind}: 'metrics.long_frame_pct' must be in [0, 100]")
    if float(metrics["dpu_us"]) < 0.0:
        raise SchemaError(f"{kind}: 'metrics.dpu_us' must be >= 0")

    _resolve_total_wakes(metrics, kind=kind)

    if "kernel_wakes_per_s" in metrics and metrics["kernel_wakes_per_s"] is not None:
        kw = metrics["kernel_wakes_per_s"]
        if not _is_number(kw):
            raise SchemaError(
                f"{kind}: 'metrics.kernel_wakes_per_s' must be a finite number, got {kw!r}"
            )
        if float(kw) < 0.0:
            raise SchemaError(f"{kind}: 'metrics.kernel_wakes_per_s' must be >= 0")

    if "timebase_traps" not in metrics:
        raise SchemaError(f"{kind}: missing required metric 'metrics.timebase_traps'")
    if not _is_int(metrics["timebase_traps"]) or metrics["timebase_traps"] < 0:
        raise SchemaError(
            f"{kind}: 'metrics.timebase_traps' must be a non-negative integer, got {metrics['timebase_traps']!r}"
        )

    if "cpuidle_l3_off_pct" in metrics:
        l3 = metrics["cpuidle_l3_off_pct"]
        if not isinstance(l3, dict):
            raise SchemaError(f"{kind}: 'metrics.cpuidle_l3_off_pct' must be an object")
        for cluster, pct in l3.items():
            if not _is_number(pct) or not (0.0 <= float(pct) <= 100.0):
                raise SchemaError(
                    f"{kind}: 'metrics.cpuidle_l3_off_pct.{cluster}' must be a number in [0, 100], got {pct!r}"
                )

    if "subsystems" in data and data["subsystems"] is not None:
        subsys = data["subsystems"]
        if not isinstance(subsys, dict):
            raise SchemaError(f"{kind}: 'subsystems' must be an object")
        for sec, fields in _SUBSYSTEM_SPEC_BY_SECTION.items():
            if sec not in subsys or subsys[sec] is None:
                continue
            sec_obj = subsys[sec]
            if not isinstance(sec_obj, dict):
                raise SchemaError(f"{kind}: 'subsystems.{sec}' must be an object")
            for old_fld, new_fld in (
                (old, new) for (s, old), new in DEPRECATED_SUBSYSTEM_FIELD_RENAMES.items() if s == sec
            ):
                if old_fld in sec_obj:
                    raise SchemaError(
                        f"{kind}: deprecated key 'subsystems.{sec}.{old_fld}' was renamed to "
                        f"'subsystems.{sec}.{new_fld}' (unit is MB/s, not Mbps)"
                    )
            for fld, vkind in fields.items():
                if fld in sec_obj and sec_obj[fld] is not None:
                    _validate_metric_value(sec_obj[fld], vkind, f"{kind}: 'subsystems.{sec}.{fld}'")

    if kind == "baseline" and "targets" in data:
        targets = data["targets"]
        if not isinstance(targets, dict):
            raise SchemaError("baseline: 'targets' must be an object")
        for budget_key in ("phase_wake_budgets_per_s", "phase_kernel_wake_budgets_per_s"):
            if budget_key in targets:
                budgets = targets[budget_key]
                if not isinstance(budgets, dict):
                    raise SchemaError(f"baseline: 'targets.{budget_key}' must be an object")
                for p_key, p_val in budgets.items():
                    if p_val is None and budget_key == "phase_kernel_wake_budgets_per_s":
                        continue
                    if not _is_number(p_val) or float(p_val) <= 0.0:
                        raise SchemaError(
                            f"baseline: 'targets.{budget_key}.{p_key}' must be > 0, got {p_val!r}"
                        )
        if "subsystems" in targets and targets["subsystems"] is not None:
            sub_targets = targets["subsystems"]
            if not isinstance(sub_targets, dict):
                raise SchemaError("baseline: 'targets.subsystems' must be an object")
            for old_tkey, new_tkey in DEPRECATED_SUBSYSTEM_TARGET_RENAMES.items():
                if old_tkey in sub_targets:
                    raise SchemaError(
                        f"baseline: deprecated key 'targets.subsystems.{old_tkey}' was renamed to "
                        f"'targets.subsystems.{new_tkey}' (unit is MB/s, not Mbps)"
                    )
            for tkey, vkind in _SUBSYSTEM_TARGET_KINDS.items():
                if tkey in sub_targets and sub_targets[tkey] is not None:
                    _validate_metric_value(
                        sub_targets[tkey], vkind, f"baseline: 'targets.subsystems.{tkey}'"
                    )

    return data


def _load_json(path: Path, *, kind: str) -> dict[str, Any]:
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except OSError as exc:
        raise SchemaError(f"{kind}: failed to read {path}: {exc}") from exc
    except json.JSONDecodeError as exc:
        raise SchemaError(f"{kind}: invalid JSON in {path}: {exc}") from exc
    return validate_record(raw, kind=kind)


def evaluate(
    candidate: dict[str, Any],
    baseline: dict[str, Any],
    *,
    phase: int = 2,
    max_long_frame_pct: float | None = None,
    require_subsystems: bool = False,
) -> dict[str, Any]:
    """Evaluate a validated candidate record against a validated baseline record."""
    if phase not in (1, 2, 3):
        raise ValueError(f"phase must be 1, 2, or 3; got {phase}")

    validate_record(candidate, kind="candidate")
    validate_record(baseline, kind="baseline")

    cm = candidate["metrics"]
    bm = baseline["metrics"]
    targets = baseline.get("targets") if isinstance(baseline.get("targets"), dict) else {}

    fps_max_reg_pct = float(targets.get("fps_max_regression_pct", DEFAULT_FPS_MAX_REGRESSION_PCT))
    dpu_max_us = float(targets.get("dpu_us_p50_max", DEFAULT_DPU_US_P50_MAX))
    traps_max = int(targets.get("timebase_traps_max", DEFAULT_TIMEBASE_TRAPS_MAX))
    soc_limit_c = float(targets.get("soc_max_c_limit", DEFAULT_SOC_MAX_C_LIMIT))

    if max_long_frame_pct is not None:
        long_frame_limit = float(max_long_frame_pct)
    else:
        long_frame_limit = float(targets.get("long_frame_pct_max", bm["long_frame_pct"]))

    raw_budgets = targets.get("phase_wake_budgets_per_s", {})
    wake_budget = float(
        raw_budgets.get(str(phase), raw_budgets.get(phase, DEFAULT_PHASE_WAKE_BUDGETS[phase]))
    )
    raw_kernel_budgets = targets.get("phase_kernel_wake_budgets_per_s", {})
    if str(phase) in raw_kernel_budgets:
        raw_kb = raw_kernel_budgets[str(phase)]
    elif phase in raw_kernel_budgets:
        raw_kb = raw_kernel_budgets[phase]
    else:
        raw_kb = DEFAULT_PHASE_KERNEL_WAKE_BUDGETS.get(phase)
    kernel_wake_budget = float(raw_kb) if raw_kb is not None else None

    raw_l3_targets = targets.get("cpuidle_l3_off_min_pct", DEFAULT_L3_OFF_MIN_PCT)
    l3_targets = {k: float(v) for k, v in raw_l3_targets.items() if _is_number(v)}

    checks: list[dict[str, Any]] = []
    failures: list[str] = []
    warnings: list[str] = []
    hints: list[dict[str, str]] = []
    seen_tools: set[str] = set()

    def _add_hint(tool: str, command: str, reason: str) -> None:
        if tool not in seen_tools:
            seen_tools.add(tool)
            hints.append({"tool": tool, "command": command, "reason": reason})

    # 1. avg_fps (> 2% regression vs baseline fails)
    cand_fps = float(cm["avg_fps"])
    base_fps = float(bm["avg_fps"])
    delta_fps = cand_fps - base_fps
    delta_pct = (delta_fps / base_fps * 100.0) if base_fps > 0.0 else 0.0
    min_fps = base_fps * (1.0 - fps_max_reg_pct / 100.0)
    fps_pass = cand_fps >= min_fps
    checks.append(
        {
            "metric": "avg_fps",
            "value": cand_fps,
            "baseline": base_fps,
            "threshold": round(min_fps, 6),
            "delta": round(delta_fps, 3),
            "delta_pct": round(delta_pct, 2),
            "pass": fps_pass,
        }
    )
    if not fps_pass:
        failures.append(
            f"avg_fps: {cand_fps:.3f} fps ({delta_fps:+.3f} fps, {delta_pct:+.2f}%) "
            f"regresses > {fps_max_reg_pct:.1f}% vs baseline {base_fps:.3f} fps"
        )
        _add_hint(
            "tools/lab/trace/to_perfetto.py",
            PERFETTO_HINT,
            "Attribute frame-rate regression and per-frame jank spans",
        )

    # 2. long_frame_pct (> baseline/threshold fails)
    cand_long = float(cm["long_frame_pct"])
    base_long = float(bm["long_frame_pct"])
    long_pass = cand_long <= long_frame_limit
    checks.append(
        {
            "metric": "long_frame_pct",
            "value": cand_long,
            "baseline": base_long,
            "threshold": long_frame_limit,
            "pass": long_pass,
        }
    )
    if not long_pass:
        failures.append(
            f"long_frame_pct: {cand_long:.3f}% exceeds threshold {long_frame_limit:.3f}%"
        )
        _add_hint(
            "tools/lab/trace/to_perfetto.py",
            PERFETTO_HINT,
            "Classify long frames and display/GPU serialization",
        )

    # 3. dpu_us p50 (> 30 us fails)
    cand_dpu = float(cm["dpu_us"])
    base_dpu = float(bm["dpu_us"])
    dpu_pass = cand_dpu <= dpu_max_us
    checks.append(
        {
            "metric": "dpu_us",
            "value": cand_dpu,
            "baseline": base_dpu,
            "threshold": dpu_max_us,
            "pass": dpu_pass,
        }
    )
    if not dpu_pass:
        failures.append(f"dpu_us: {cand_dpu:.1f} us exceeds p50 limit {dpu_max_us:.1f} us")
        _add_hint(
            "tools/lab/trace/to_perfetto.py",
            PERFETTO_HINT,
            "Inspect FlipWork / SwapProgram DPU latency outliers",
        )

    # 4. timebase_traps (> 0 fails)
    cand_traps = int(cm["timebase_traps"])
    traps_pass = cand_traps <= traps_max
    checks.append(
        {
            "metric": "timebase_traps",
            "value": cand_traps,
            "baseline": int(bm["timebase_traps"]),
            "threshold": traps_max,
            "pass": traps_pass,
        }
    )
    if not traps_pass:
        failures.append(f"timebase_traps: {cand_traps} exceeds limit {traps_max}")

    # 5a. total_wakes_per_s (legacy alias: idle_wakes_per_s; strictly < phase budget)
    cand_total_wakes, total_source_field = _resolve_total_wakes(cm, kind="candidate")
    base_total_wakes, _ = _resolve_total_wakes(bm, kind="baseline")
    wakes_pass = cand_total_wakes < wake_budget
    checks.append(
        {
            "metric": "total_wakes_per_s",
            "legacy_alias": "idle_wakes_per_s",
            "source_field": total_source_field,
            "value": cand_total_wakes,
            "baseline": base_total_wakes,
            "threshold": wake_budget,
            "operator": "<",
            "unit": "wakes/s",
            "phase": phase,
            "semantics": TOTAL_WAKES_SEMANTICS,
            "pass": wakes_pass,
        }
    )
    if not wakes_pass:
        alias_note = (
            " (from legacy alias idle_wakes_per_s)"
            if total_source_field == "idle_wakes_per_s"
            else ""
        )
        failures.append(
            f"total_wakes_per_s{alias_note}: {cand_total_wakes:.1f} wakes/s "
            f"exceeds Phase {phase} budget < {wake_budget:.1f} wakes/s"
        )
        _add_hint(
            "tools/lab/powertop/muyu-powertop",
            POWERTOP_HINT,
            "Rank top idle timer/IPI wake sources and cluster residency",
        )

    # 5b. kernel_wakes_per_s (excludes WindowServer fixed ~240/s; Phase 2 target <= 200.0 wakes/s)
    raw_cand_kernel = cm.get("kernel_wakes_per_s")
    raw_base_kernel = bm.get("kernel_wakes_per_s")
    base_kernel_wakes = float(raw_base_kernel) if raw_base_kernel is not None else None
    if raw_cand_kernel is None:
        if kernel_wake_budget is not None:
            warnings.append(
                f"kernel_wakes_per_s: omitted (Phase {phase} target <= {kernel_wake_budget:.1f} wakes/s "
                "not evaluated; WindowServer fixed ~240/s is included in total_wakes_per_s)"
            )
    else:
        cand_kernel_wakes = float(raw_cand_kernel)
        if cand_kernel_wakes > cand_total_wakes:
            warnings.append(
                f"kernel_wakes_per_s: {cand_kernel_wakes:.1f} exceeds total_wakes_per_s "
                f"({cand_total_wakes:.1f}); verify sampling windows match"
            )
        if kernel_wake_budget is None:
            checks.append(
                {
                    "metric": "kernel_wakes_per_s",
                    "value": cand_kernel_wakes,
                    "baseline": base_kernel_wakes,
                    "threshold": None,
                    "operator": "<=",
                    "unit": "wakes/s",
                    "phase": phase,
                    "gating": False,
                    "semantics": KERNEL_WAKES_SEMANTICS,
                    "pass": True,
                }
            )
            warnings.append(
                f"kernel_wakes_per_s: {cand_kernel_wakes:.1f} wakes/s "
                f"(no Phase {phase} target set; skipped gating)"
            )
        else:
            kernel_pass = cand_kernel_wakes <= kernel_wake_budget
            checks.append(
                {
                    "metric": "kernel_wakes_per_s",
                    "value": cand_kernel_wakes,
                    "baseline": base_kernel_wakes,
                    "threshold": kernel_wake_budget,
                    "operator": "<=",
                    "unit": "wakes/s",
                    "phase": phase,
                    "gating": True,
                    "semantics": KERNEL_WAKES_SEMANTICS,
                    "pass": kernel_pass,
                }
            )
            if not kernel_pass:
                failures.append(
                    f"kernel_wakes_per_s: {cand_kernel_wakes:.1f} wakes/s "
                    f"exceeds Phase {phase} target <= {kernel_wake_budget:.1f} wakes/s"
                )
                _add_hint(
                    "tools/lab/powertop/muyu-powertop",
                    POWERTOP_HINT,
                    "Isolate kernel timer/IPI wake sources separately from WindowServer cadence",
                )

    # 6. soc_max_c (>= 80.0 fails)
    cand_soc = float(cm["soc_max_c"])
    soc_pass = cand_soc < soc_limit_c
    checks.append(
        {
            "metric": "soc_max_c",
            "value": cand_soc,
            "baseline": float(bm["soc_max_c"]),
            "threshold": soc_limit_c,
            "pass": soc_pass,
        }
    )
    if not soc_pass:
        failures.append(f"soc_max_c: {cand_soc:.1f} C >= thermal ceiling {soc_limit_c:.1f} C")
        _add_hint(
            "tools/lab/powertop/muyu-powertop",
            POWERTOP_HINT,
            "Inspect power draw and thermal contributors",
        )

    # Optional non-blocking warning: cpuidle l3-off targets
    if isinstance(cm.get("cpuidle_l3_off_pct"), dict):
        l3 = cm["cpuidle_l3_off_pct"]
        for cluster, min_pct in l3_targets.items():
            if cluster in l3 and float(l3[cluster]) < min_pct:
                warnings.append(
                    f"cpuidle_l3_off_pct.{cluster}: {float(l3[cluster]):.1f}% below target >= {min_pct:.1f}%"
                )

    # 7. Subsystem functional performance gates (Wi-Fi, Storage, USB-NCM, Bluetooth, Audio placeholder)
    raw_sub_targets = targets.get("subsystems")
    sub_targets = raw_sub_targets if isinstance(raw_sub_targets, dict) else {}
    subsys = candidate.get("subsystems")
    if subsys is None:
        if require_subsystems:
            checks.append(
                {
                    "metric": "subsystems",
                    "value": None,
                    "baseline": None,
                    "threshold": "present",
                    "pass": False,
                }
            )
            failures.append(
                "subsystems: missing required 'subsystems' section (--require-subsystems)"
            )
        else:
            warnings.append(
                "subsystems: omitted (legacy v1 record); functional subsystem gates were not evaluated"
            )
    else:
        for sec, fld, tkey, direction, _vkind, unit, is_audio in SUBSYSTEM_METRIC_SPECS:
            sec_obj = subsys.get(sec)
            threshold = sub_targets.get(tkey)
            metric_name = f"subsystems.{sec}.{fld}"
            if not isinstance(sec_obj, dict) or sec_obj.get(fld) is None:
                if threshold is not None and not is_audio:
                    checks.append(
                        {
                            "metric": metric_name,
                            "value": None,
                            "baseline": None,
                            "threshold": threshold,
                            "unit": unit,
                            "gating": True,
                            "pass": False,
                        }
                    )
                    failures.append(
                        f"{metric_name}: missing expected metric (baseline target '{tkey}' = {threshold} {unit})"
                    )
                continue
            val = sec_obj[fld]
            if threshold is None:
                checks.append(
                    {
                        "metric": metric_name,
                        "value": val,
                        "baseline": None,
                        "threshold": None,
                        "unit": unit,
                        "gating": False,
                        "pass": True,
                    }
                )
                if is_audio:
                    warnings.append(
                        f"{metric_name}: {val} {unit} (audio gate placeholder; non-blocking until baseline target is populated)"
                    )
                else:
                    warnings.append(
                        f"{metric_name}: {val} {unit} (no baseline target '{tkey}' set yet; skipped gating)"
                    )
                continue

            if direction == "min":
                ok = float(val) >= float(threshold)
            else:
                ok = float(val) <= float(threshold)

            checks.append(
                {
                    "metric": metric_name,
                    "value": val,
                    "baseline": None,
                    "threshold": threshold,
                    "unit": unit,
                    "gating": True,
                    "pass": ok,
                }
            )
            if not ok:
                if direction == "min":
                    failures.append(
                        f"{metric_name}: {val} {unit} below minimum target >= {threshold} {unit}"
                    )
                else:
                    failures.append(
                        f"{metric_name}: {val} {unit} exceeds maximum target <= {threshold} {unit}"
                    )

    gate_pass = len(failures) == 0
    return {
        "schema_version": SCHEMA_VERSION,
        "candidate_id": candidate.get("record_id", "unknown"),
        "baseline_id": baseline.get("record_id", "unknown"),
        "phase": phase,
        "gate_pass": gate_pass,
        "wake_metrics_semantics": {
            "total_wakes_per_s": TOTAL_WAKES_SEMANTICS,
            "kernel_wakes_per_s": KERNEL_WAKES_SEMANTICS,
        },
        "checks": checks,
        "failures": failures,
        "warnings": warnings,
        "attribution_hints": hints,
    }


def _slugify(text: str) -> str:
    slug = re.sub(r"[^A-Za-z0-9._-]+", "-", text.strip()).strip("-")
    return slug or "run"


def record_run(
    candidate: dict[str, Any],
    verdict: dict[str, Any],
    *,
    history_dir: Path,
    name: str | None = None,
    now: datetime | None = None,
) -> Path:
    """Write a timestamped candidate record with embedded gate verdict into history_dir."""
    history_dir.mkdir(parents=True, exist_ok=True)
    ts = (now or datetime.now(timezone.utc)).astimezone(timezone.utc)
    stamp = ts.strftime("%Y-%m-%dT%H%M%SZ")
    label = _slugify(name or str(candidate.get("record_id") or "candidate"))
    out_path = history_dir / f"{stamp}-{label}.json"

    record = dict(candidate)
    record.setdefault("date", ts.strftime("%Y-%m-%d"))
    record["recorded_at"] = ts.isoformat()
    record["phase"] = verdict["phase"]
    record["gate_pass"] = verdict["gate_pass"]
    record["gate_failures"] = list(verdict["failures"])
    record["gate_verdict"] = verdict

    out_path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8")
    return out_path


def parse_args(argv: list[str] | None = None) -> argparse.Namespace:
    parser = argparse.ArgumentParser(
        description="Compare a candidate perf/power JSON record against docs/perf-history/baseline.json."
    )
    parser.add_argument("candidate", type=Path, help="Path to candidate JSON record")
    parser.add_argument(
        "--baseline",
        type=Path,
        default=DEFAULT_BASELINE_PATH,
        help=f"Path to baseline JSON (default: {DEFAULT_BASELINE_PATH})",
    )
    parser.add_argument(
        "--phase",
        type=int,
        choices=(1, 2, 3),
        default=2,
        help="Active phase wake budget (default: 2)",
    )
    parser.add_argument(
        "--max-long-frame-pct",
        type=float,
        default=None,
        help="Optional override for long_frame_pct ceiling (defaults to baseline)",
    )
    parser.add_argument(
        "--history-dir",
        type=Path,
        default=DEFAULT_HISTORY_DIR,
        help=f"Directory used by --record (default: {DEFAULT_HISTORY_DIR})",
    )
    parser.add_argument(
        "--record",
        action="store_true",
        help="Write a timestamped JSON record (with verdict) into --history-dir",
    )
    parser.add_argument(
        "--record-name",
        type=str,
        default=None,
        help="Optional filename label when using --record",
    )
    parser.add_argument(
        "--require-subsystems",
        action="store_true",
        help="Fail the gate if the candidate JSON omits the 'subsystems' section",
    )
    return parser.parse_args(argv)


def main(argv: list[str] | None = None) -> int:
    args = parse_args(argv)
    try:
        baseline = _load_json(args.baseline, kind="baseline")
        candidate = _load_json(args.candidate, kind="candidate")
        verdict = evaluate(
            candidate,
            baseline,
            phase=args.phase,
            max_long_frame_pct=args.max_long_frame_pct,
            require_subsystems=args.require_subsystems,
        )
    except SchemaError as exc:
        print(json.dumps({"error": str(exc), "gate_pass": False}, indent=2), file=sys.stderr)
        return 2

    if args.record:
        rec_name = args.record_name or str(candidate.get("record_id") or args.candidate.stem)
        out_path = record_run(
            candidate,
            verdict,
            history_dir=args.history_dir,
            name=rec_name,
        )
        verdict["recorded_path"] = str(out_path)

    print(json.dumps(verdict, indent=2))
    return 0 if verdict["gate_pass"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
