#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verdict and boot-mode logic for tools/iterate.sh."""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import sys
from typing import Any


def resolve_boot_mode(
    requested: str,
    *,
    cp1_ready: bool = False,
    esp_deployed: bool = False,
    muyucore_applied: Any = None,
) -> str:
    """Resolve effective reboot mode ('fastboot' or 'normal')."""
    if requested in ("fastboot", "normal"):
        return requested
    if requested != "auto":
        raise ValueError(f"unsupported boot mode: {requested}")
    if cp1_ready:
        return "normal"
    if esp_deployed and muyucore_applied:
        return "normal"
    return "fastboot"


def _load_json(path: Path | None) -> dict[str, Any] | None:
    if path is None or not path.is_file():
        return None
    raw = path.read_text(encoding="utf-8").strip()
    if not raw:
        return None
    return json.loads(raw)


def _avg(values: list[float]) -> float | None:
    return (sum(values) / len(values)) if values else None


def evaluate_verdict(
    steps: dict[str, dict[str, Any]],
    health: dict[str, Any] | None = None,
    bench: dict[str, Any] | None = None,
    *,
    min_fps: float = 55.0,
    max_long_pct: float = 15.0,
    max_soc_c: float = 80.0,
    require_health: bool = True,
    require_bench: bool = True,
) -> dict[str, Any]:
    """Compute a structured PASS/FAIL verdict from step statuses, health, and bench JSON."""
    reasons: list[str] = []
    metrics: dict[str, Any] = {}

    total_ms = 0
    for name, info in steps.items():
        status = info.get("status", "unknown")
        elapsed_ms = int(info.get("elapsed_ms", 0) or 0)
        total_ms += elapsed_ms
        if status not in ("pass", "skip"):
            reasons.append(f"step '{name}' {status}: {info.get('detail', 'failed')}")

    if require_health:
        if health is None:
            reasons.append("health data missing")
        else:
            if not health.get("ok", False):
                reasons.append("health reported ok=false")
            ws = health.get("windowserver") or {}
            if not ws.get("pid"):
                reasons.append("WindowServer PID not running")
            else:
                metrics["windowserver_pid"] = ws.get("pid")
            thermal = health.get("thermal") or {}
            soc_c = thermal.get("soc_c")
            if soc_c is not None:
                metrics["health_soc_c"] = soc_c
                if float(soc_c) >= max_soc_c:
                    reasons.append(f"health SoC temp {soc_c}C >= limit {max_soc_c}C")

    if require_bench:
        if bench is None:
            reasons.append("bench data missing")
        else:
            if not bench.get("ok", False):
                reasons.append("bench reported ok=false")
            rows = bench.get("results") or []
            if not rows:
                reasons.append("bench returned no round results")
            else:
                fps_vals = [float(r["avg_fps"]) for r in rows if r.get("avg_fps") is not None]
                long_vals = [float(r["long_frame_pct"]) for r in rows if r.get("long_frame_pct") is not None]
                dpu_vals = [float(r["dpu_work_p50_us"]) for r in rows if r.get("dpu_work_p50_us") is not None]
                soc_vals = [float(r["peak_soc_c"]) for r in rows if r.get("peak_soc_c") is not None]

                avg_fps = _avg(fps_vals)
                avg_long = _avg(long_vals)
                avg_dpu = _avg(dpu_vals)
                peak_soc = max(soc_vals) if soc_vals else None

                if avg_fps is not None:
                    metrics["avg_fps"] = round(avg_fps, 3)
                    if avg_fps < min_fps:
                        reasons.append(f"avg_fps {avg_fps:.2f} < min_fps {min_fps:.2f}")
                else:
                    reasons.append("bench missing avg_fps")

                if avg_long is not None:
                    metrics["long_frame_pct"] = round(avg_long, 3)
                    if avg_long > max_long_pct:
                        reasons.append(f"long_frame_pct {avg_long:.2f}% > max {max_long_pct:.2f}%")

                if avg_dpu is not None:
                    metrics["dpu_work_p50_us"] = round(avg_dpu, 1)

                if peak_soc is not None:
                    metrics["peak_soc_c"] = round(peak_soc, 1)
                    if peak_soc >= max_soc_c:
                        reasons.append(f"bench peak SoC temp {peak_soc:.1f}C >= limit {max_soc_c:.1f}C")

    verdict = "PASS" if not reasons else "FAIL"
    return {
        "verdict": verdict,
        "ok": verdict == "PASS",
        "reasons": reasons,
        "metrics": metrics,
        "thresholds": {
            "min_fps": min_fps,
            "max_long_pct": max_long_pct,
            "max_soc_c": max_soc_c,
        },
        "total_elapsed_ms": total_ms,
        "steps": steps,
    }


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)

    bm = sub.add_parser("boot-mode", help="Resolve effective boot mode")
    bm.add_argument("--requested", default="auto", choices=["auto", "fastboot", "normal"])
    bm.add_argument("--cp1-ready", action="store_true")
    bm.add_argument("--esp-deployed", action="store_true")
    bm.add_argument("--health-json", type=Path, default=None)

    ev = sub.add_parser("evaluate", help="Evaluate iterate run verdict")
    ev.add_argument("--steps-json", type=Path, required=True)
    ev.add_argument("--health-json", type=Path, default=None)
    ev.add_argument("--bench-json", type=Path, default=None)
    ev.add_argument("--min-fps", type=float, default=55.0)
    ev.add_argument("--max-long-pct", type=float, default=15.0)
    ev.add_argument("--max-soc-c", type=float, default=80.0)
    ev.add_argument("--no-require-health", action="store_true")
    ev.add_argument("--no-require-bench", action="store_true")
    ev.add_argument("--out", type=Path, default=None)

    args = ap.parse_args(argv)
    if args.cmd == "boot-mode":
        health = _load_json(args.health_json)
        applied = health.get("muyucore_applied") if health else None
        mode = resolve_boot_mode(
            args.requested,
            cp1_ready=args.cp1_ready,
            esp_deployed=args.esp_deployed,
            muyucore_applied=applied,
        )
        print(mode)
        return 0

    steps = _load_json(args.steps_json) or {}
    health = _load_json(args.health_json)
    bench = _load_json(args.bench_json)
    result = evaluate_verdict(
        steps,
        health=health,
        bench=bench,
        min_fps=args.min_fps,
        max_long_pct=args.max_long_pct,
        max_soc_c=args.max_soc_c,
        require_health=not args.no_require_health,
        require_bench=not args.no_require_bench,
    )
    rendered = json.dumps(result, indent=2, sort_keys=True) + "\n"
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(rendered, encoding="utf-8")
    sys.stdout.write(rendered)
    return 0 if result["ok"] else 1


if __name__ == "__main__":
    raise SystemExit(main())
