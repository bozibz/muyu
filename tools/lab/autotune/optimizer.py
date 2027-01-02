#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Constrained Bayesian auto-tuner with optuna backend and zero-dep TPE fallback."""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
import math
from pathlib import Path
import plistlib
import random
import sys
import time
from typing import Callable, Mapping, Sequence

if __package__ in (None, ""):
    sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
    from autotune.search_space import ParamSpec, SYSCTL_WHITELIST, validate_params
else:
    from .search_space import ParamSpec, SYSCTL_WHITELIST, validate_params

MIN_FPS = 118.0
MAX_SOC_TEMP_C = 77.0
HARD_PAUSE_TEMP_C = 78.0


@dataclass(frozen=True)
class TrialMetrics:
    fps: float
    jank_pct: float
    power_mw: float
    soc_temp_c: float


@dataclass(frozen=True)
class TrialRecord:
    trial_id: int
    params: dict[str, int]
    metrics: TrialMetrics
    feasible: bool
    thermal_pause: bool
    loss: float
    backend: str


def is_feasible(m: TrialMetrics, min_fps: float = MIN_FPS, max_temp_c: float = MAX_SOC_TEMP_C) -> bool:
    return m.fps >= min_fps and m.soc_temp_c < max_temp_c


def scalar_loss(m: TrialMetrics, min_fps: float = MIN_FPS, max_temp_c: float = MAX_SOC_TEMP_C) -> float:
    """Minimize jank_pct and power_mw subject to fps >= min_fps and soc_temp_c < max_temp_c."""
    base = m.jank_pct * 10.0 + (m.power_mw / 1000.0)
    penalty = 0.0
    if m.fps < min_fps:
        penalty += 1000.0 + (min_fps - m.fps) * 50.0
    if m.soc_temp_c >= max_temp_c:
        penalty += 1000.0 + (m.soc_temp_c - max_temp_c) * 100.0
    return base + penalty


def compute_pareto_front(trials: Sequence[TrialRecord]) -> list[TrialRecord]:
    """Return non-dominated feasible trials minimizing (jank_pct, power_mw)."""
    feasible = [t for t in trials if t.feasible]
    front: list[TrialRecord] = []
    for cand in feasible:
        dominated = False
        for other in feasible:
            if other is cand:
                continue
            no_worse = (other.metrics.jank_pct <= cand.metrics.jank_pct
                        and other.metrics.power_mw <= cand.metrics.power_mw)
            strictly_better = (other.metrics.jank_pct < cand.metrics.jank_pct
                               or other.metrics.power_mw < cand.metrics.power_mw)
            if no_worse and strictly_better:
                dominated = True
                break
        if not dominated:
            front.append(cand)
    front.sort(key=lambda t: (t.metrics.jank_pct, t.metrics.power_mw, -t.metrics.fps))
    # Deduplicate identical param sets while keeping best ordering.
    seen: set[tuple[tuple[str, int], ...]] = set()
    unique: list[TrialRecord] = []
    for t in front:
        key = tuple(sorted(t.params.items()))
        if key not in seen:
            seen.add(key)
            unique.append(t)
    return unique


class ZeroDepTPESampler:
    """Zero-dependency discrete TPE-inspired sampler (Bergstra et al. mechanism, stdlib only)."""

    def __init__(self, space: Sequence[ParamSpec], seed: int = 42, startup_trials: int = 8,
                 gamma: float = 0.25, candidates: int = 24) -> None:
        self.space = tuple(space)
        self.rng = random.Random(seed)
        self.startup_trials = startup_trials
        self.gamma = gamma
        self.candidates = candidates
        self.history: list[tuple[dict[str, int], float]] = []

    def suggest(self) -> dict[str, int]:
        if len(self.history) < self.startup_trials:
            return {p.name: self.rng.choice(p.all_values()) for p in self.space}

        ordered = sorted(self.history, key=lambda item: item[1])
        n_good = max(1, int(math.ceil(len(ordered) * self.gamma)))
        good = [item[0] for item in ordered[:n_good]]
        bad = [item[0] for item in ordered[n_good:]] or [ordered[-1][0]]

        best_cand: dict[str, int] | None = None
        best_score = -math.inf
        for _ in range(self.candidates):
            cand: dict[str, int] = {}
            log_ratio = 0.0
            for p in self.space:
                vals = p.all_values()
                # Sample from smoothed empirical distribution of good trials.
                good_counts = {v: 1.0 for v in vals}
                bad_counts = {v: 1.0 for v in vals}
                for g in good:
                    good_counts[g[p.name]] += 1.0
                for b in bad:
                    bad_counts[b[p.name]] += 1.0
                # Soft neighbor kernel for ordered integer ranges.
                if p.kind == "int_range" and p.step > 0:
                    weights = []
                    for v in vals:
                        w = 0.0
                        for gv, gc in good_counts.items():
                            dist = abs(v - gv) / p.step
                            w += gc * math.exp(-0.5 * (dist ** 2))
                        weights.append(w)
                    choice = self.rng.choices(vals, weights=weights, k=1)[0]
                else:
                    choice = self.rng.choices(vals, weights=[good_counts[v] for v in vals], k=1)[0]
                cand[p.name] = choice
                g_prob = good_counts[choice] / (len(good) + len(vals))
                b_prob = bad_counts[choice] / (len(bad) + len(vals))
                log_ratio += math.log(max(g_prob, 1e-9) / max(b_prob, 1e-9))
            if log_ratio > best_score:
                best_score = log_ratio
                best_cand = cand
        assert best_cand is not None
        return best_cand

    def tell(self, params: dict[str, int], loss: float) -> None:
        self.history.append((dict(params), loss))


def has_optuna() -> bool:
    try:
        import optuna  # noqa: F401
        return True
    except ImportError:
        return False


def run_optimization(
    objective: Callable[[dict[str, int]], TrialMetrics],
    *,
    n_trials: int = 30,
    space: Sequence[ParamSpec] = SYSCTL_WHITELIST,
    seed: int = 42,
    backend: str = "auto",
    min_fps: float = MIN_FPS,
    max_temp_c: float = MAX_SOC_TEMP_C,
    hard_pause_temp_c: float = HARD_PAUSE_TEMP_C,
    max_thermal_pauses: int = 3,
    cooldown_cb: Callable[[float], None] | None = None,
) -> dict:
    """Run constrained Bayesian optimization with hard thermal pause protection."""
    use_optuna = (backend == "optuna") or (backend == "auto" and has_optuna())
    if backend == "optuna" and not use_optuna:
        raise RuntimeError("optuna backend requested but optuna is not installed")
    active_backend = "optuna" if use_optuna else "builtin-tpe"

    records: list[TrialRecord] = []
    thermal_pauses = 0
    aborted_reason: str | None = None

    def eval_one(trial_id: int, raw_params: dict[str, int]) -> TrialRecord:
        nonlocal thermal_pauses
        params = validate_params(raw_params)
        metrics = objective(params)
        paused = metrics.soc_temp_c >= hard_pause_temp_c
        if paused:
            thermal_pauses += 1
            if cooldown_cb is not None:
                cooldown_cb(metrics.soc_temp_c)
        feas = (not paused) and is_feasible(metrics, min_fps=min_fps, max_temp_c=max_temp_c)
        loss = scalar_loss(metrics, min_fps=min_fps, max_temp_c=max_temp_c)
        if paused:
            loss += 5000.0
        rec = TrialRecord(
            trial_id=trial_id,
            params=params,
            metrics=metrics,
            feasible=feas,
            thermal_pause=paused,
            loss=loss,
            backend=active_backend,
        )
        records.append(rec)
        return rec

    if use_optuna:
        import optuna
        optuna.logging.set_verbosity(optuna.logging.WARNING)
        sampler = optuna.samplers.TPESampler(seed=seed)
        study = optuna.create_study(direction="minimize", sampler=sampler)
        for tid in range(n_trials):
            trial = study.ask()
            params: dict[str, int] = {}
            for p in space:
                if p.kind == "choice":
                    params[p.name] = int(trial.suggest_categorical(p.name, list(p.choices)))
                else:
                    assert p.low is not None and p.high is not None
                    params[p.name] = int(trial.suggest_int(p.name, p.low, p.high, step=p.step))
            rec = eval_one(tid, params)
            study.tell(trial, rec.loss)
            if thermal_pauses >= max_thermal_pauses:
                aborted_reason = f"thermal_pause_limit_reached({thermal_pauses})"
                break
    else:
        sampler = ZeroDepTPESampler(space=space, seed=seed)
        for tid in range(n_trials):
            params = sampler.suggest()
            rec = eval_one(tid, params)
            sampler.tell(params, rec.loss)
            if thermal_pauses >= max_thermal_pauses:
                aborted_reason = f"thermal_pause_limit_reached({thermal_pauses})"
                break

    pareto = compute_pareto_front(records)
    return {
        "schema_version": 1,
        "backend": active_backend,
        "constraints": {
            "min_fps": min_fps,
            "max_soc_temp_c": max_temp_c,
            "hard_pause_temp_c": hard_pause_temp_c,
        },
        "total_trials": len(records),
        "feasible_trials": sum(1 for r in records if r.feasible),
        "thermal_pauses": thermal_pauses,
        "aborted_reason": aborted_reason,
        "pareto_front": [asdict(r) for r in pareto],
        "trials": [asdict(r) for r in records],
    }


def export_misc_profiles_plist(result: Mapping, out_path: str | Path) -> bytes:
    """Export Pareto-front winners as a Misc.Profiles XML plist snippet."""
    profiles = []
    for idx, item in enumerate(result.get("pareto_front", [])):
        m = item["metrics"]
        profiles.append({
            "Name": f"autotune-pareto-{idx + 1}",
            "Description": (
                f"fps={m['fps']:.2f} jank={m['jank_pct']:.2f}% "
                f"power={m['power_mw']:.0f}mW soc={m['soc_temp_c']:.1f}C"
            ),
            "Enabled": False,
            "SysctlOverrides": dict(sorted(item["params"].items())),
            "Metrics": {
                "fps": float(m["fps"]),
                "jank_pct": float(m["jank_pct"]),
                "power_mw": float(m["power_mw"]),
                "soc_temp_c": float(m["soc_temp_c"]),
            },
            "SourceTrial": int(item["trial_id"]),
        })
    doc = {
        "Misc": {
            "Profiles": profiles,
            "AutotuneMeta": {
                "Backend": str(result.get("backend", "unknown")),
                "Constraints": dict(result.get("constraints", {})),
                "TotalTrials": int(result.get("total_trials", 0)),
                "FeasibleTrials": int(result.get("feasible_trials", 0)),
            },
        }
    }
    raw = plistlib.dumps(doc, fmt=plistlib.FMT_XML, sort_keys=True)
    Path(out_path).write_bytes(raw)
    return raw


def synthetic_objective(params: Mapping[str, int]) -> TrialMetrics:
    """Deterministic host-only synthetic model approximating SM8635 drag workload."""
    gov = params["machdep.muyu_cpu_governor"]
    dl = params["machdep.muyu_cpu_deadline_dvfs"]
    cap_p = params["machdep.muyu_cpu_cap_perf"]
    cap_x = params["machdep.muyu_cpu_cap_prime"]
    turbo = params["machdep.muyu_gpu_turbo_busy_pct"]
    mb = params["machdep.muyu_gpu_mailbox_backoff_max_ms"]

    fps = 114.5 + 0.04 * (cap_p - 50) + 0.03 * (cap_x - 50) + 0.8 * gov + 0.7 * dl - 0.03 * max(0, turbo - 70)
    if mb >= 16:
        fps -= 0.4
    fps = min(120.0, fps)

    jank = max(0.05, 3.2 - 0.025 * (cap_p - 50) - 0.015 * (cap_x - 50) - 0.65 * gov - 0.55 * dl + 0.02 * max(0, mb - 4))
    power = (
        6100.0
        + 26.0 * (cap_p - 50)
        + 22.0 * (cap_x - 50)
        + 400.0 * max(0, 75 - turbo) / 10.0
        - 160.0 * math.log2(max(1, mb))
        - 180.0 * gov
        + 90.0 * dl
    )
    temp = 66.5 + 0.12 * (cap_p - 50) + 0.10 * (cap_x - 50) + 0.045 * max(0, 75 - turbo) - 0.35 * gov
    return TrialMetrics(fps=round(fps, 3), jank_pct=round(jank, 3), power_mw=round(power, 1), soc_temp_c=round(temp, 2))


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--backend", choices=("auto", "optuna", "builtin"), default="auto")
    parser.add_argument("--trials", type=int, default=30)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--out-json")
    parser.add_argument("--out-plist")
    parser.add_argument("--dry-run", action="store_true", help="Run against the synthetic host model")
    args = parser.parse_args(argv)

    if not args.dry_run:
        print("Live device runner requires explicit W4 lab-agent hook; pass --dry-run on host.", file=sys.stderr)
        return 2

    def cooldown(temp_c: float) -> None:
        print(f"[safety] thermal pause triggered at soc_temp={temp_c:.1f}C (>= {HARD_PAUSE_TEMP_C:.1f}C)")
        if not args.dry_run:
            time.sleep(30.0)

    result = run_optimization(
        synthetic_objective,
        n_trials=args.trials,
        seed=args.seed,
        backend=args.backend,
        cooldown_cb=cooldown,
    )
    if args.out_json:
        Path(args.out_json).write_text(json.dumps(result, indent=2) + "\n", encoding="utf-8")
    if args.out_plist:
        export_misc_profiles_plist(result, args.out_plist)
    print(
        f"backend={result['backend']} trials={result['total_trials']} "
        f"feasible={result['feasible_trials']} pareto={len(result['pareto_front'])} "
        f"thermal_pauses={result['thermal_pauses']}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
