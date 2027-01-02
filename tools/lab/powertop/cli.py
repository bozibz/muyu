# SPDX-License-Identifier: BSD-2-Clause-Patent
"""CLI formatting and subcommands for muyu-powertop."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
import time
from typing import Dict, List, Mapping, Optional, Sequence

from .collectors import (
    DEFAULT_TOGGLES,
    SystemCollector,
    build_report,
    load_fixture_bundle,
    run_differential_toggle,
)
from .models import DiffResult, PowerSample


def _fmt_num(val: Optional[float], unit: str = "", digits: int = 1) -> str:
    if val is None:
        return "n/a"
    return f"{val:.{digits}f}{unit}"


def format_report_table(report: Mapping[str, object]) -> str:
    """Format a powertop report dict as clean human-readable aligned tables."""
    lines: List[str] = []
    ps = report.get("power_summary", {})
    assert isinstance(ps, Mapping)
    lines.append(
        f"muyu-powertop  window={report.get('window_s', 0)}s  samples={report.get('sample_count', 0)}"
    )
    lines.append("=" * 78)
    lines.append(
        "Power: "
        f"load={_fmt_num(ps.get('load_mw_avg'), ' mW', 0)}  "
        f"batt={_fmt_num(ps.get('battery_mw_avg'), ' mW', 0)}  "
        f"V={_fmt_num(ps.get('voltage_mv_avg'), ' mV', 0)}  "
        f"I={_fmt_num(ps.get('current_ma_avg'), ' mA', 0)}  "
        f"SoC={_fmt_num(ps.get('soc_c_avg'), ' C')}  "
        f"Bat={_fmt_num(ps.get('battery_c_avg'), ' C')}"
    )
    bl_str = _fmt_num(ps.get("brightness_nits"), " nits", 0)
    if bl_str == "n/a":
        bl_str = _fmt_num(ps.get("brightness_level"), "", 0)
    live = ps.get("live_mhz") or {}
    req = ps.get("request_mhz") or {}
    lines.append(
        f"State: profile={ps.get('profile') or 'n/a'}  ac={ps.get('ac')}  "
        f"soc_pct={ps.get('percent')}%  brightness={bl_str}  "
        f"refresh={_fmt_num(ps.get('refresh_hz'), ' Hz', 0)}  "
        f"live_MHz={live.get('E', '-')}/{live.get('P', '-')}/{live.get('X', '-')}  "
        f"req_MHz={req.get('E', '-')}/{req.get('P', '-')}/{req.get('X', '-')}"
    )

    res = report.get("residency", {})
    assert isinstance(res, Mapping)
    lines.append("")
    lines.append(f"CPU Idle Residency (mean idle={res.get('mean_idle_pct', 0):.1f}%, deep={res.get('mean_deep_idle_pct', 0):.1f}%, active={res.get('mean_active_pct', 0):.1f}%)")
    if res.get("note"):
        lines.append(f"  note: {res['note']}")
    rows = res.get("rows", [])
    if rows:
        lines.append(f"{'CPU':<5} {'Cls':<4} {'WFI%':>6} {'pc%':>6} {'rail%':>6} {'l3off%':>7} {'Deep%':>6} {'Act%':>6} {'sWFI':>5} {'den':>4}")
        lines.append("-" * 70)
        for r in rows:
            sp = r["state_pct"]
            lines.append(
                f"cpu{r['cpu']:<2} {r['cluster']:<4} "
                f"{sp.get('wfi', 0.0):>6.1f} {sp.get('pc', 0.0):>6.1f} "
                f"{sp.get('rail-pc', 0.0):>6.1f} {sp.get('l3-off', 0.0):>7.1f} "
                f"{r['deep_idle_pct']:>6.1f} {r['active_pct']:>6.1f} "
                f"{r['short_wfi_delta']:>5d} {r['denied_delta']:>4d}"
            )
    else:
        lines.append("  (no cpuidle residency rows available)")

    wakes = report.get("wake_sources", [])
    lines.append("")
    lines.append("Top Wake Sources (wakes/sec):")
    if wakes:
        lines.append(f"{'Kind':<9} {'Source':<32} {'Delta':>8} {'Wakes/s':>10}")
        lines.append("-" * 64)
        for w in wakes:
            lines.append(f"{w['kind']:<9} {w['name']:<32} {w['count']:>8d} {w['rate_per_s']:>10.2f}")
    else:
        lines.append("  (no wake source deltas recorded)")

    em = report.get("energy_model", {})
    assert isinstance(em, Mapping)
    cp = em.get("cluster_est_mw", {})
    lines.append("")
    lines.append(
        "Estimated CPU Energy Model "
        f"(E={cp.get('E', 0)} mW, P={cp.get('P', 0)} mW, X={cp.get('X', 0)} mW, total={cp.get('total', 0)} mW)"
    )
    if em.get("note"):
        lines.append(f"  note: {em['note']}")
    procs = em.get("top_processes", [])
    if procs:
        lines.append(f"{'PID':>6} {'Process':<24} {'CPU(s)':>8} {'Est(mJ)':>9} {'Est(mW)':>9} {'IdleW/s':>8} {'OPP':>12}")
        lines.append("-" * 82)
        for p in procs:
            iws = f"{p['idle_wakes_per_s']:.1f}" if p.get("idle_wakes_per_s") is not None else "-"
            opp = f"{p['assumed_cluster']}@{p['assumed_mhz']:.0f}MHz"
            lines.append(
                f"{p['pid']:>6d} {p['name'][:24]:<24} {p['delta_cpu_s']:>8.3f} "
                f"{p['est_energy_mj']:>9.2f} {p['est_power_mw']:>9.2f} {iws:>8} {opp:>12}"
            )
    else:
        lines.append("  (no active process deltas recorded)")
    return "\n".join(lines)


def format_diff_table(results: Sequence[DiffResult]) -> str:
    """Format differential subsystem toggle results as an aligned table."""
    lines = [
        "muyu-powertop differential summary (delta = toggled - baseline)",
        "=" * 78,
        f"{'Subsystem':<14} {'Action':<8} {'Base mW':>9} {'Tog mW':>9} {'Delta mW':>10} {'dWake/s':>9} {'dDeep%':>8}",
        "-" * 78,
    ]
    for r in results:
        lines.append(
            f"{r.subsystem:<14} {r.action:<8} "
            f"{_fmt_num(r.baseline_load_mw, '', 0):>9} "
            f"{_fmt_num(r.toggled_load_mw, '', 0):>9} "
            f"{_fmt_num(r.delta_load_mw, '', 0):>10} "
            f"{r.delta_wake_per_s:>+9.2f} "
            f"{(_fmt_num(r.delta_deep_idle_pct, '%', 1) if r.delta_deep_idle_pct is not None else 'n/a'):>8}"
        )
        if r.notes:
            lines.append(f"  note: {r.notes}")
    return "\n".join(lines)


def _cmd_sample(args: argparse.Namespace) -> int:
    if args.from_fixture:
        fdir = Path(args.from_fixture)
        before = load_fixture_bundle(fdir, prefix="before_")
        after = load_fixture_bundle(fdir, prefix="after_")
        samples: List[PowerSample] = [before.power, after.power]
    else:
        collector = SystemCollector()
        before = collector.snapshot()
        samples = [before.power]
        deadline = time.monotonic() + max(0.0, args.duration)
        after = before
        while time.monotonic() < deadline:
            time.sleep(min(args.interval, max(0.05, deadline - time.monotonic())))
            snap = collector.snapshot()
            samples.append(snap.power)
            after = snap
    report = build_report(before, after, samples, top_n=args.top)
    if args.json:
        print(json.dumps(report, indent=2))
    else:
        print(format_report_table(report))
    if args.output:
        Path(args.output).write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return 0


def _cmd_diff(args: argparse.Namespace) -> int:
    names = [n.strip() for n in args.toggle.split(",") if n.strip()]
    unknown = [n for n in names if n not in DEFAULT_TOGGLES]
    if unknown:
        print(f"muyu-powertop: unknown toggle(s): {', '.join(unknown)}", file=sys.stderr)
        return 2
    collector = SystemCollector()
    results: List[DiffResult] = []
    for name in names:
        res = run_differential_toggle(
            collector=collector,
            spec=DEFAULT_TOGGLES[name],
            settle_s=args.settle,
            measure_s=args.duration,
            interval_s=args.interval,
            apply_changes=bool(args.apply),
        )
        results.append(res)
    if args.json:
        print(json.dumps([r.to_dict() for r in results], indent=2))
    else:
        print(format_diff_table(results))
    if args.output:
        Path(args.output).write_text(json.dumps([r.to_dict() for r in results], indent=2) + "\n", encoding="utf-8")
    return 0


def _cmd_analyze(args: argparse.Namespace) -> int:
    data = json.loads(Path(args.input).read_text(encoding="utf-8"))
    if args.json:
        print(json.dumps(data, indent=2))
    else:
        print(format_report_table(data))
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="muyu-powertop",
        description="Power sampling, wake attribution, residency, energy model, and differential profiler for muyu.",
    )
    sub = parser.add_subparsers(dest="command", required=True)

    p_sample = sub.add_parser("sample", help="Sample power, cpuidle residency, wakes, and process energy.")
    p_sample.add_argument("--duration", type=float, default=5.0, help="Sampling window in seconds (default: 5).")
    p_sample.add_argument("--interval", type=float, default=1.0, help="Sample interval in seconds (default: 1).")
    p_sample.add_argument("--top", type=int, default=15, help="Rows to show per ranking table (default: 15).")
    p_sample.add_argument("--from-fixture", help="Replay before_*/after_* text fixtures from a directory.")
    p_sample.add_argument("--json", action="store_true", help="Emit JSON output instead of tables.")
    p_sample.add_argument("--output", help="Also write JSON report to this path.")
    p_sample.set_defaults(func=_cmd_sample)

    p_diff = sub.add_parser("diff", help="Measure delta mW and wake delta across subsystem toggles.")
    p_diff.add_argument(
        "--toggle",
        default="wifi,bt,refresh_rate,gpu_min_freq",
        help="Comma-separated toggles (default: wifi,bt,refresh_rate,gpu_min_freq).",
    )
    p_diff.add_argument("--settle", type=float, default=3.0, help="Settle seconds after each toggle (default: 3).")
    p_diff.add_argument("--duration", type=float, default=5.0, help="Measure seconds per state (default: 5).")
    p_diff.add_argument("--interval", type=float, default=1.0, help="Power sample interval in seconds (default: 1).")
    p_diff.add_argument("--apply", action="store_true", help="Actually execute toggle/restore commands (default: dry-run).")
    p_diff.add_argument("--json", action="store_true", help="Emit JSON output instead of tables.")
    p_diff.add_argument("--output", help="Also write JSON diff results to this path.")
    p_diff.set_defaults(func=_cmd_diff)

    p_an = sub.add_parser("analyze", help="Render a previously saved JSON report as tables.")
    p_an.add_argument("input", help="Path to JSON report file.")
    p_an.add_argument("--json", action="store_true", help="Pretty-print JSON.")
    p_an.set_defaults(func=_cmd_analyze)

    return parser


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
