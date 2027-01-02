#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Unit tests for tools/bench/post-z70-smoke.py (pure offline)."""
from __future__ import annotations

import importlib.util
import json
from pathlib import Path
import tempfile
import unittest

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_PATH = REPO_ROOT / "tools" / "bench" / "post-z70-smoke.py"


def _load_module():
    spec = importlib.util.spec_from_file_location("post_z70_smoke", TOOL_PATH)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


MOD = _load_module()


def _passing_mock_bundle() -> dict:
    return {
        "video_z67h": {
            "coherent_0": {
                "hfi_cmd_drain_mid_gop": 0,
                "dropped_frames": 0,
                "hash_mismatches": 0,
                "decode_fps": 119.8,
            },
            "coherent_1": {
                "hfi_cmd_drain_mid_gop": 0,
                "dropped_frames": 0,
                "hash_mismatches": 0,
                "decode_fps": 124.5,
            },
        },
        "audio_z67h": {
            "ar_seq_err_local": 0,
            "prime_anchor_skew_us": 140.0,
            "xruns": 0,
        },
        "metal_conformance": {
            "raw_output": "Suite complete: 362/362 passed, 0 failed, 0 skipped\n",
        },
        "unixnu_bench_delta": {
            "metrics": {
                "gpu_compute_gflops": 995.0,
                "gpu_fill_mpix_s": 4220.0,
                "mem_copy_gbps": 33.1,
                "mem_read_gbps": 36.2,
                "mem_write_gbps": 28.4,
                "mem_latency_ns": 86.5,
            },
        },
        "finger_drag_120hz": {
            "window": {"seconds": 5.0, "target_hz": 120.0},
            "diagnosis": "桌面完成速率接近目标",
            "stages": {
                "matrix": {"rate": 120.0, "gaps_over_1_5T": 0},
                "hid_ok": {"rate": 119.6, "gaps_over_1_5T": 0},
                "present": {"rate": 118.8, "gaps_over_1_5T": 1},
                "latch": {"rate": 118.6, "gaps_over_1_5T": 1},
            },
            "latency_ms": {
                "irq_latch_est": {"p50": 11.2, "p95": 17.8, "p99": 20.4, "max": 22.1, "n": 580},
            },
        },
        "ble_hid_post_sleep": {
            "pre_sleep_interval_ms": 7.5,
            "conn_interval_ms": 7.5,
            "report_rate_hz": 133.3,
        },
    }


class TestPostZ70Smoke(unittest.TestCase):
    def test_dry_run_plan_generates_all_6_gates_without_device_access(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_json = Path(td) / "plan.json"
            out_md = Path(td) / "plan.md"
            rc = MOD.main([
                "--dry-run",
                "--host", "192.0.2.10",
                "--out", str(out_json),
                "--md", str(out_md),
            ])
            self.assertEqual(rc, 0)
            report = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(report["overall_verdict"], "PLANNED")
            self.assertEqual(len(report["plan"]), 6)
            step_names = [p["step"] for p in report["plan"]]
            self.assertEqual(step_names, list(MOD.ALL_STEPS))
            drag_plan = [p for p in report["plan"] if p["step"] == "finger_drag_120hz"][0]
            self.assertTrue(any("tools/bench/finger_drag.py" in c for c in drag_plan["commands"]))
            self.assertIn("dry-run / plan", out_md.read_text(encoding="utf-8"))

    def test_all_passing_mock_results_grade_pass(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            mock_path = Path(td) / "mock.json"
            out_json = Path(td) / "report.json"
            out_md = Path(td) / "report.md"
            mock_path.write_text(json.dumps(_passing_mock_bundle()), encoding="utf-8")
            rc = MOD.main([
                "--mock-results", str(mock_path),
                "--out", str(out_json),
                "--md", str(out_md),
            ])
            self.assertEqual(rc, 0)
            report = json.loads(out_json.read_text(encoding="utf-8"))
            self.assertEqual(report["overall_verdict"], "PASS")
            self.assertEqual(report["summary"], {"pass": 6, "warn": 0, "fail": 0})
            self.assertIn("`PASS`", out_md.read_text(encoding="utf-8"))

    def test_video_mid_gop_drain_and_dropped_frames_fail(self) -> None:
        bad = {
            "coherent_0": {"hfi_cmd_drain_mid_gop": 1, "dropped_frames": 0, "hash_mismatches": 0},
            "coherent_1": {"hfi_cmd_drain_mid_gop": 0, "dropped_frames": 2, "hash_mismatches": 0},
        }
        res = MOD.grade_video_z67h(bad)
        self.assertEqual(res["verdict"], "FAIL")
        self.assertTrue(any("HFI_CMD_DRAIN" in r for r in res["reasons"]))
        self.assertTrue(any("dropped_frames" in r for r in res["reasons"]))

        single_arm = {"coherent_0": {"hfi_cmd_drain_mid_gop": 0, "dropped_frames": 0, "hash_mismatches": 0}}
        self.assertEqual(MOD.grade_video_z67h(single_arm)["verdict"], "WARN")

    def test_audio_ar_seq_err_local_and_prime_anchor_thresholds(self) -> None:
        self.assertEqual(
            MOD.grade_audio_z67h({"ar_seq_err_local": 1, "prime_anchor_skew_us": 50.0})["verdict"],
            "FAIL",
        )
        self.assertEqual(
            MOD.grade_audio_z67h({"ar_seq_err_local": 0, "prime_anchor_skew_us": 900.0})["verdict"],
            "WARN",
        )
        self.assertEqual(
            MOD.grade_audio_z67h({"ar_seq_err_local": 0, "prime_anchor_skew_us": 2500.0})["verdict"],
            "FAIL",
        )

    def test_metal_conformance_parser_and_grading(self) -> None:
        raw = "\n".join([
            "[PASS] shader_compute_basic",
            "[PASS] texture_blit_2d",
            "[FAIL] icb_indirect_draw_tess",
            "[SKIP] raytracing_inline_rtu",
        ])
        parsed = MOD.parse_metal_conformance_output(raw)
        self.assertEqual(parsed["passed"], 2)
        self.assertEqual(parsed["failed"], 1)
        self.assertEqual(parsed["skipped"], 1)
        self.assertEqual(parsed["failed_cases"], ["icb_indirect_draw_tess"])

        graded = MOD.grade_metal_conformance({"raw_output": raw})
        self.assertEqual(graded["verdict"], "FAIL")

        warn_graded = MOD.grade_metal_conformance({"passed": 360, "failed": 0, "skipped": 2})
        self.assertEqual(warn_graded["verdict"], "WARN")

    def test_unixnu_bench_delta_warn_and_fail_thresholds(self) -> None:
        # 3.5% GPU regression -> WARN
        warn_res = MOD.grade_unixnu_bench_delta({
            "metrics": {"gpu_compute_gflops": 945.7, "mem_copy_gbps": 32.5, "mem_latency_ns": 88.0}
        })
        self.assertEqual(warn_res["verdict"], "WARN")

        # 8% latency increase (worse) -> FAIL
        fail_res = MOD.grade_unixnu_bench_delta({
            "metrics": {"gpu_compute_gflops": 980.0, "mem_latency_ns": 95.5}
        })
        self.assertEqual(fail_res["verdict"], "FAIL")

    def test_finger_drag_warn_and_fail_thresholds(self) -> None:
        base = _passing_mock_bundle()["finger_drag_120hz"]
        # 111.0/s is between 90% (108) and 95% (114) -> WARN
        warn_case = json.loads(json.dumps(base))
        warn_case["stages"]["latch"]["rate"] = 111.0
        self.assertEqual(MOD.grade_finger_drag_120hz(warn_case)["verdict"], "WARN")

        # 98.0/s < 90% -> FAIL
        fail_case = json.loads(json.dumps(base))
        fail_case["stages"]["present"]["rate"] = 98.0
        self.assertEqual(MOD.grade_finger_drag_120hz(fail_case)["verdict"], "FAIL")

    def test_ble_hid_post_sleep_30ms_regression_fails(self) -> None:
        # 30 ms / 33 Hz post-sleep degradation -> FAIL
        fail_res = MOD.grade_ble_hid_post_sleep({"conn_interval_ms": 30.0, "report_rate_hz": 33.3})
        self.assertEqual(fail_res["verdict"], "FAIL")

        # 11.25 ms / 88.9 Hz partial fallback -> WARN
        warn_res = MOD.grade_ble_hid_post_sleep({"conn_interval_ms": 11.25, "report_rate_hz": 88.9})
        self.assertEqual(warn_res["verdict"], "WARN")

    def test_cli_exit_codes_for_fail_and_strict_warn(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            bundle = _passing_mock_bundle()
            bundle["ble_hid_post_sleep"] = {"conn_interval_ms": 11.25, "report_rate_hz": 88.9}
            p_warn = Path(td) / "warn.json"
            p_warn.write_text(json.dumps(bundle), encoding="utf-8")
            self.assertEqual(MOD.main(["--mock-results", str(p_warn), "--out", str(Path(td) / "w_out.json")]), 0)
            self.assertEqual(
                MOD.main(["--mock-results", str(p_warn), "--strict-warn", "--out", str(Path(td) / "ws_out.json")]),
                2,
            )

            bundle["ble_hid_post_sleep"] = {"conn_interval_ms": 30.0, "report_rate_hz": 33.3}
            p_fail = Path(td) / "fail.json"
            p_fail.write_text(json.dumps(bundle), encoding="utf-8")
            self.assertEqual(MOD.main(["--mock-results", str(p_fail), "--out", str(Path(td) / "f_out.json")]), 1)


if __name__ == "__main__":
    unittest.main()
