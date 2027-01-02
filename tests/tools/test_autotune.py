# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/lab/autotune/ using synthetic objectives."""
from __future__ import annotations

from pathlib import Path
import plistlib
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/lab"))

from autotune.optimizer import (  # noqa: E402
    HARD_PAUSE_TEMP_C,
    TrialMetrics,
    compute_pareto_front,
    export_misc_profiles_plist,
    run_optimization,
    synthetic_objective,
)
from autotune.search_space import validate_params  # noqa: E402


class TestAutotune(unittest.TestCase):
    def test_whitelist_rejects_unknown_and_out_of_range(self) -> None:
        ok = validate_params({
            "machdep.muyu_cpu_governor": 1,
            "machdep.muyu_cpu_deadline_dvfs": 0,
            "machdep.muyu_cpu_cap_perf": 85,
            "machdep.muyu_cpu_cap_prime": 75,
            "machdep.muyu_gpu_turbo_busy_pct": 70,
            "machdep.muyu_gpu_mailbox_backoff_max_ms": 4,
        })
        self.assertEqual(ok["machdep.muyu_cpu_cap_perf"], 85)
        with self.assertRaises(ValueError):
            validate_params({"kern.bootargs": 1})
        with self.assertRaises(ValueError):
            validate_params({"machdep.muyu_cpu_cap_perf": 99})
        with self.assertRaises(ValueError):
            validate_params({"machdep.muyu_cpu_governor": True})

    def test_synthetic_optimization_finds_feasible_pareto_and_exports_plist(self) -> None:
        res = run_optimization(
            synthetic_objective,
            n_trials=40,
            seed=7,
            backend="builtin",
        )
        self.assertEqual(res["backend"], "builtin-tpe")
        self.assertEqual(res["total_trials"], 40)
        self.assertGreater(res["feasible_trials"], 0)
        self.assertGreater(len(res["pareto_front"]), 0)
        self.assertEqual(res["thermal_pauses"], 0)

        for item in res["pareto_front"]:
            m = item["metrics"]
            self.assertGreaterEqual(m["fps"], 118.0)
            self.assertLess(m["soc_temp_c"], 77.0)

        with tempfile.TemporaryDirectory() as tmp:
            plist_path = Path(tmp) / "profiles.plist"
            export_misc_profiles_plist(res, plist_path)
            loaded = plistlib.loads(plist_path.read_bytes())
            profiles = loaded["Misc"]["Profiles"]
            self.assertEqual(len(profiles), len(res["pareto_front"]))
            self.assertFalse(profiles[0]["Enabled"])
            self.assertIn("machdep.muyu_gpu_turbo_busy_pct", profiles[0]["SysctlOverrides"])

    def test_hard_thermal_pause_stops_run(self) -> None:
        paused_temps: list[float] = []

        def hot_objective(_params: dict[str, int]) -> TrialMetrics:
            return TrialMetrics(fps=120.0, jank_pct=0.2, power_mw=9000.0, soc_temp_c=HARD_PAUSE_TEMP_C + 0.5)

        res = run_optimization(
            hot_objective,
            n_trials=20,
            seed=1,
            backend="builtin",
            max_thermal_pauses=2,
            cooldown_cb=paused_temps.append,
        )
        self.assertEqual(res["thermal_pauses"], 2)
        self.assertEqual(res["total_trials"], 2)
        self.assertEqual(res["feasible_trials"], 0)
        self.assertEqual(len(paused_temps), 2)
        self.assertIsNotNone(res["aborted_reason"])

    def test_pareto_front_filters_dominated_points(self) -> None:
        from autotune.optimizer import TrialRecord

        def rec(tid: int, cap: int, jank: float, pwr: float, feas: bool = True) -> TrialRecord:
            return TrialRecord(
                trial_id=tid,
                params={"machdep.muyu_cpu_cap_perf": cap},
                metrics=TrialMetrics(fps=119.0, jank_pct=jank, power_mw=pwr, soc_temp_c=74.0),
                feasible=feas,
                thermal_pause=False,
                loss=jank * 10.0 + pwr / 1000.0,
                backend="builtin-tpe",
            )

        front = compute_pareto_front([
            rec(0, 80, 1.0, 7500.0),   # Pareto
            rec(1, 85, 0.5, 8200.0),   # Pareto
            rec(2, 90, 1.2, 8000.0),   # dominated by 0
            rec(3, 95, 0.2, 6000.0, feas=False),  # infeasible ignored
        ])
        self.assertEqual([t.trial_id for t in front], [1, 0])


if __name__ == "__main__":
    unittest.main()
