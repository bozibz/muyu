# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host unit tests for tools/powertop (parsers, ranking, residency, energy model, diff, android guard)."""
from __future__ import annotations

import contextlib
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

TOOLS_DIR = Path(__file__).resolve().parents[2]
if str(TOOLS_DIR) not in sys.path:
    sys.path.insert(0, str(TOOLS_DIR))

from powertop import android_baseline  # noqa: E402
from powertop.cli import format_diff_table, format_report_table, main as cli_main  # noqa: E402
from powertop.collectors import (  # noqa: E402
    DEFAULT_TOGGLES,
    RawBundle,
    build_report,
    load_fixture_bundle,
    run_differential_toggle,
)
from powertop.models import (  # noqa: E402
    CpuCoreIdle,
    CpuIdleSnapshot,
    CpuIdleState,
    PowerSample,
    ProcessSample,
    SM8635_OPP_TABLES,
    WakeSource,
    compute_diff,
    compute_residency_delta,
    core_power_mw,
    estimate_cluster_power_mw,
    estimate_process_energy,
    lookup_opp_voltage_mv,
    rank_wake_sources,
)
from powertop.parsers import (  # noqa: E402
    merge_power_sample,
    parse_dmesg_wakes,
    parse_ioreg_backlight,
    parse_ioreg_interrupts,
    parse_ioreg_smart_battery,
    parse_ktrace_or_wake_log,
    parse_muyu_thermal,
    parse_piano_cpuidle,
    parse_piano_cpuidle_raw,
    parse_ps_cputime,
    parse_ps_processes,
    parse_top_idlew,
)

SAMPLE_THERMAL = (
    "ms=123456 sample_ms=500 valid=35 soc=455 cpu=448 gpu=420 video=400 ddr=410 "
    "camera=390 modem=385 aoss=405 battery=340 pmic=-2049 unit=deciC stage=0 band=0 "
    "gpuCap=0 critical=0 shutdown=0 fallback=0 profile=battery ac=0 percent=72 "
    "load_mW=5086 battery_mW=-5086 busy_valid=1 busy_pct=22/8/1 "
    "live_MHz=1344/1594/1325 request_MHz=1344/1594/1325 clamp_episodes=0/0/0 low_live=0/0/0 gov=1"
)

SAMPLE_SMART_BATTERY = """
+-o AppleSmartBattery  <class AppleSmartBattery, id 0x100000201>
  {
    "ExternalConnected" = No
    "CurrentCapacity" = 72
    "Voltage" = 7850
    "InstantAmperage" = -648
    "Temperature" = 3420
    "PowerTelemetryData" = {
      "SystemVoltageIn" = 0
      "SystemCurrentIn" = 0
      "SystemPowerIn" = 0
      "BatteryPower" = -5086
      "SystemLoad" = 5086
    }
  }
"""

SAMPLE_BACKLIGHT = """
+-o PianoBacklight  <class PianoBacklight, id 0x100000300>
  {
    "BrightnessNits" = 180
    "BrightnessLevel" = 420
  }
"""

SAMPLE_CPUIDLE_RAW_BEFORE = """
freq_hz=19200000 now_ticks=192000000 now_ns=10000000000 level=3 max=3 mode=osi
cpu=0 ready=1 state=wfi entries=100 ticks=1920000 ns=100000000 rejected=0 denied=0 state=pc entries=50 ticks=19200000 ns=1000000000 rejected=1 denied=0 state=rail-pc entries=20 ticks=38400000 ns=2000000000 rejected=0 denied=1 state=l3-off entries=10 ticks=19200000 ns=1000000000 rejected=0 denied=0 short_wfi=5 timer=200 ipi=80 reset_resumes=70 inflight_ns=0
cpu=3 ready=1 state=wfi entries=50 ticks=960000 ns=50000000 rejected=0 denied=0 state=pc entries=30 ticks=19200000 ns=1000000000 rejected=0 denied=0 state=rail-pc entries=40 ticks=76800000 ns=4000000000 rejected=0 denied=0 state=l3-off entries=10 ticks=19200000 ns=1000000000 rejected=0 denied=0 short_wfi=1 timer=100 ipi=20 reset_resumes=80 inflight_ns=0
cpu=7 ready=0
"""

SAMPLE_CPUIDLE_RAW_AFTER = """
freq_hz=19200000 now_ticks=384000000 now_ns=20000000000 level=3 max=3 mode=osi
cpu=0 ready=1 state=wfi entries=120 ticks=28800000 ns=1500000000 rejected=0 denied=0 state=pc entries=60 ticks=57600000 ns=3000000000 rejected=1 denied=0 state=rail-pc entries=25 ticks=76800000 ns=4000000000 rejected=0 denied=3 state=l3-off entries=12 ticks=28800000 ns=1500000000 rejected=0 denied=0 short_wfi=9 timer=350 ipi=140 reset_resumes=85 inflight_ns=0
cpu=3 ready=1 state=wfi entries=55 ticks=10560000 ns=550000000 rejected=0 denied=0 state=pc entries=35 ticks=38400000 ns=2000000000 rejected=0 denied=0 state=rail-pc entries=50 ticks=153600000 ns=8000000000 rejected=0 denied=0 state=l3-off entries=15 ticks=48000000 ns=2500000000 rejected=0 denied=0 short_wfi=1 timer=130 ipi=30 reset_resumes=100 inflight_ns=0
cpu=7 ready=0
"""

SAMPLE_CPUIDLE_LEGACY = """
level 3 of 3, OS-initiated mode, latency limit 4294967295 us; psci version 0x10001, CPU_SUSPEND features 3
cpu0 state wfi entries 120 residency 12.5%, state pc entries 60 residency 20.0%, state rail-pc entries 25 residency 40.0%, state l3-off entries 12 residency 15.0% (denied 3, rejected 1, last error 0, 85 through the reset vector)
cpu7 not idle yet
"""

SAMPLE_DMESG = """
piano-cpuidle: wakeups c0..7(t/i/sw): 0(120/40/3) 1(80/20/1) 7(10/2/0)
piano-cpuidle: sigp nop=5 ast=30 def=4 xcall=2 tmr=100 oth=1 rebal_skip=0 deny=0
"""

SAMPLE_IOREG_IRQ = """
+-o PianoWifi  <class PianoWifi, id 0x100000401>
  {
    "InterruptCount" = 4200
    "IRQ12Count" = 150
  }
+-o MuyuTouch  <class MuyuTouch, id 0x100000402>
  {
    "IODeviceInterruptCount" = 60
  }
"""

SAMPLE_TOP = """
Processes: 100 total, 2 running, 98 sleeping, 500 threads
PID    COMMAND          %CPU TIME     IDLEW   CSW
123    WindowServer     15.0 01:12.50 1500+   4.2K
456    PerfPowerServ    2.5  00:05.10 300     900
Processes: 100 total, 2 running, 98 sleeping, 500 threads
PID    COMMAND          %CPU TIME     IDLEW   CSW
123    WindowServer     18.0 01:14.50 2000+   5.2K
456    PerfPowerServ    5.0  00:05.60 400     1100
"""

SAMPLE_PS = """
  PID  %CPU     TIME COMM
  123  15.2 01:12.50 /System/Library/PrivateFrameworks/SkyLight.framework/WindowServer
  456   3.1 02:03:04 /usr/libexec/PerfPowerServices
  789   0.5 1-00:01:02.50 kernel_task
"""


class ParserTests(unittest.TestCase):
    def test_parse_muyu_thermal(self) -> None:
        parsed = parse_muyu_thermal(SAMPLE_THERMAL)
        self.assertEqual(parsed["valid"], 35)
        self.assertEqual(parsed["soc_deci_c"], 455)
        self.assertNotIn("pmic_deci_c", parsed)  # sentinel -2049 stripped
        self.assertEqual(parsed["load_mw"], 5086.0)
        self.assertEqual(parsed["battery_mw"], -5086.0)
        self.assertFalse(parsed["ac"])
        self.assertEqual(parsed["percent"], 72)
        self.assertEqual(parsed["live_mhz"], {"E": 1344, "P": 1594, "X": 1325})
        self.assertEqual(parsed["busy_pct"], {"E": 22, "P": 8, "X": 1})

    def test_parse_smart_battery_and_merge(self) -> None:
        batt = parse_ioreg_smart_battery(SAMPLE_SMART_BATTERY)
        self.assertEqual(batt["voltage_mv"], 7850.0)
        self.assertEqual(batt["current_ma"], -648.0)
        self.assertEqual(batt["load_mw"], 5086.0)
        self.assertEqual(batt["battery_mw"], -5086.0)
        self.assertEqual(batt["battery_deci_c"], 342)
        self.assertFalse(batt["ac"])

        bl = parse_ioreg_backlight(SAMPLE_BACKLIGHT)
        self.assertEqual(bl["brightness_nits"], 180.0)
        self.assertEqual(bl["brightness_level"], 420.0)

        merged = merge_power_sample(1.0, parse_muyu_thermal(SAMPLE_THERMAL), batt, bl, refresh_hz=120.0)
        self.assertEqual(merged.load_mw, 5086.0)
        self.assertEqual(merged.voltage_mv, 7850.0)
        self.assertEqual(merged.refresh_hz, 120.0)
        self.assertEqual(merged.brightness_nits, 180.0)

    def test_merge_power_fallback_v_times_i(self) -> None:
        merged = merge_power_sample(2.0, battery={"voltage_mv": 8000.0, "current_ma": -500.0})
        self.assertEqual(merged.battery_mw, -4000.0)
        self.assertIn("load_mW unavailable", merged.source_notes)

    def test_parse_piano_cpuidle_raw_and_legacy(self) -> None:
        raw = parse_piano_cpuidle_raw(SAMPLE_CPUIDLE_RAW_AFTER)
        self.assertTrue(raw.is_raw)
        self.assertEqual(raw.freq_hz, 19200000)
        self.assertEqual(raw.mode, "osi")
        self.assertEqual(raw.cores[0].states["rail-pc"].residency_ns, 4000000000)
        self.assertEqual(raw.cores[0].denied_total, 3)
        self.assertFalse(raw.cores[7].ready)

        legacy = parse_piano_cpuidle(SAMPLE_CPUIDLE_LEGACY)
        self.assertFalse(legacy.is_raw)
        self.assertEqual(legacy.cores[0].states["rail-pc"].legacy_residency_pct, 40.0)
        self.assertEqual(legacy.cores[0].denied_total, 3)
        self.assertEqual(legacy.cores[0].reset_resumes, 85)
        self.assertFalse(legacy.cores[7].ready)

    def test_parse_wakes_and_processes(self) -> None:
        dm = parse_dmesg_wakes(SAMPLE_DMESG)
        self.assertEqual(dm[("timer", "cpu0:timer")], 120)
        self.assertEqual(dm[("irq", "cpu0:ipi")], 40)
        self.assertEqual(dm[("sigp", "sigp:ast")], 30)

        ir = parse_ioreg_interrupts(SAMPLE_IOREG_IRQ)
        self.assertEqual(ir[("kext", "PianoWifi")], 4200)
        self.assertEqual(ir[("irq", "PianoWifi:irq12")], 150)
        self.assertEqual(ir[("kext", "MuyuTouch")], 60)

        kt = parse_ktrace_or_wake_log("kext PianoWifi 500\nirq=gic:32 wakes=120\n")
        self.assertEqual(kt[("kext", "PianoWifi")], 500)
        self.assertEqual(kt[("irq", "gic:32")], 120)

        self.assertAlmostEqual(parse_ps_cputime("01:12.50"), 72.5)
        self.assertAlmostEqual(parse_ps_cputime("02:03:04"), 7384.0)
        self.assertAlmostEqual(parse_ps_cputime("1-00:01:02.50"), 86462.5)

        ps = parse_ps_processes(SAMPLE_PS)
        self.assertEqual(len(ps), 3)
        self.assertEqual(ps[0].name, "WindowServer")

        top = parse_top_idlew(SAMPLE_TOP)
        self.assertEqual(len(top), 2)
        self.assertEqual(top[0].idle_wakes, 2000)
        self.assertEqual(top[0].csw, 5200)


class MathTests(unittest.TestCase):
    def test_residency_delta_math_and_clamping(self) -> None:
        before = parse_piano_cpuidle_raw(SAMPLE_CPUIDLE_RAW_BEFORE)
        after = parse_piano_cpuidle_raw(SAMPLE_CPUIDLE_RAW_AFTER)
        res = compute_residency_delta(before, after)
        self.assertAlmostEqual(res.window_s, 10.0)
        self.assertEqual(len(res.rows), 2)

        c0 = next(r for r in res.rows if r.cpu == 0)
        self.assertAlmostEqual(c0.state_pct["wfi"], 14.0)      # (1.5 - 0.1) / 10
        self.assertAlmostEqual(c0.state_pct["pc"], 20.0)       # (3.0 - 1.0) / 10
        self.assertAlmostEqual(c0.state_pct["rail-pc"], 20.0)  # (4.0 - 2.0) / 10
        self.assertAlmostEqual(c0.state_pct["l3-off"], 5.0)    # (1.5 - 1.0) / 10
        self.assertAlmostEqual(c0.deep_idle_pct, 45.0)
        self.assertAlmostEqual(c0.idle_pct, 59.0)
        self.assertAlmostEqual(c0.active_pct, 41.0)
        self.assertEqual(c0.short_wfi_delta, 4)
        self.assertEqual(c0.denied_delta, 2)
        self.assertEqual(c0.reset_resumes_delta, 15)

        # Counter reset handling
        reset_res = compute_residency_delta(after, before)
        self.assertEqual(reset_res.rows, [])
        self.assertIn("non-positive", reset_res.note)

        # Legacy fallback
        legacy = parse_piano_cpuidle(SAMPLE_CPUIDLE_LEGACY)
        leg_res = compute_residency_delta(legacy, legacy)
        self.assertEqual(len(leg_res.rows), 1)
        self.assertAlmostEqual(leg_res.rows[0].deep_idle_pct, 75.0)

    def test_wake_ranking(self) -> None:
        before = {("kext", "PianoWifi"): 100, ("irq", "gic:10"): 50, ("kext", "IdleDrv"): 20}
        after = {("kext", "PianoWifi"): 600, ("irq", "gic:10"): 150, ("kext", "IdleDrv"): 20, ("kext", "Gpu"): 1100}
        ranked = rank_wake_sources(before, after, window_s=5.0)
        self.assertEqual([w.name for w in ranked], ["Gpu", "PianoWifi", "gic:10"])
        self.assertAlmostEqual(ranked[0].rate_per_s, 220.0)
        self.assertAlmostEqual(ranked[1].rate_per_s, 100.0)
        self.assertAlmostEqual(ranked[2].rate_per_s, 20.0)

    def test_energy_model_opp_anchors_and_processes(self) -> None:
        self.assertEqual(len(SM8635_OPP_TABLES["E"]), 15)
        self.assertEqual(len(SM8635_OPP_TABLES["P"]), 20)
        self.assertEqual(len(SM8635_OPP_TABLES["X"]), 18)

        # Documented anchor knees from MuyuThermalGuard.h / SchedGovernor.h
        self.assertEqual(lookup_opp_voltage_mv("E", 1344.0), 676.0)
        self.assertEqual(lookup_opp_voltage_mv("E", 1478.4), 704.0)
        self.assertEqual(lookup_opp_voltage_mv("E", 1593.6), 800.0)
        self.assertEqual(lookup_opp_voltage_mv("P", 1593.6), 704.0)
        self.assertEqual(lookup_opp_voltage_mv("P", 2073.6), 800.0)
        self.assertEqual(lookup_opp_voltage_mv("X", 2304.0), 800.0)

        # Monotonic V^2 * f power scaling & cluster hierarchy (E < P < X at same freq)
        p_e_low = core_power_mw("E", 1344.0)
        p_e_high = core_power_mw("E", 1593.6)
        self.assertLess(p_e_low, p_e_high)
        self.assertLess(core_power_mw("E", 1593.6), core_power_mw("P", 1593.6))
        self.assertLess(core_power_mw("P", 1593.6), core_power_mw("X", 1593.6))

        before_p = [
            ProcessSample(pid=1, name="bg", cpu_time_s=10.0, idle_wakes=100, cluster_hint="E"),
            ProcessSample(pid=2, name="prime", cpu_time_s=10.0, idle_wakes=100, cluster_hint="X"),
        ]
        after_p = [
            ProcessSample(pid=1, name="bg", cpu_time_s=11.0, idle_wakes=110, cluster_hint="E"),
            ProcessSample(pid=2, name="prime", cpu_time_s=11.0, idle_wakes=160, cluster_hint="X"),
        ]
        est = estimate_process_energy(before_p, after_p, window_s=5.0, live_mhz={"E": 1344, "P": 1594, "X": 2304})
        self.assertEqual(est[0].name, "prime")
        self.assertGreater(est[0].est_energy_mj, est[1].est_energy_mj)
        self.assertAlmostEqual(est[0].idle_wakes_per_s or 0.0, 12.0)

        res = compute_residency_delta(
            parse_piano_cpuidle_raw(SAMPLE_CPUIDLE_RAW_BEFORE),
            parse_piano_cpuidle_raw(SAMPLE_CPUIDLE_RAW_AFTER),
        )
        cp = estimate_cluster_power_mw(res, {"E": 1344, "P": 1594, "X": 2304})
        self.assertGreater(cp["total"], 0.0)
        self.assertEqual(cp["X"], 0.0)  # cpu7 was ready=0

    def test_differential_calculation(self) -> None:
        base_s = [PowerSample(0.0, load_mw=5100.0, battery_mw=-5100.0), PowerSample(1.0, load_mw=5060.0, battery_mw=-5060.0)]
        tog_s = [PowerSample(5.0, load_mw=4800.0, battery_mw=-4800.0), PowerSample(6.0, load_mw=4840.0, battery_mw=-4840.0)]
        base_w = [WakeSource("kext", "PianoWifi", 500, 100.0), WakeSource("kext", "MuyuTouch", 25, 5.0)]
        tog_w = [WakeSource("kext", "PianoWifi", 10, 2.0), WakeSource("kext", "MuyuTouch", 25, 5.0)]
        diff = compute_diff("wifi", "off", base_s, tog_s, base_w, tog_w, baseline_deep_idle_pct=40.0, toggled_deep_idle_pct=68.5)
        self.assertAlmostEqual(diff.baseline_load_mw or 0.0, 5080.0)
        self.assertAlmostEqual(diff.toggled_load_mw or 0.0, 4820.0)
        self.assertAlmostEqual(diff.delta_load_mw or 0.0, -260.0)
        self.assertAlmostEqual(diff.delta_wake_per_s, -98.0)
        self.assertAlmostEqual(diff.delta_deep_idle_pct or 0.0, 28.5)
        self.assertEqual(diff.wake_deltas[0]["name"], "PianoWifi")
        txt = format_diff_table([diff])
        self.assertIn("wifi", txt)
        self.assertIn("-260", txt)


class EndToEndFixtureTests(unittest.TestCase):
    def test_fixture_replay_and_cli_json_and_table(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            d = Path(tmp)
            (d / "before_timestamp.txt").write_text("10.0\n")
            (d / "after_timestamp.txt").write_text("20.0\n")
            (d / "before_muyu_thermal.txt").write_text(SAMPLE_THERMAL)
            (d / "after_muyu_thermal.txt").write_text(SAMPLE_THERMAL)
            (d / "before_smart_battery.txt").write_text(SAMPLE_SMART_BATTERY)
            (d / "after_smart_battery.txt").write_text(SAMPLE_SMART_BATTERY)
            (d / "before_backlight.txt").write_text(SAMPLE_BACKLIGHT)
            (d / "after_backlight.txt").write_text(SAMPLE_BACKLIGHT)
            (d / "before_piano_cpuidle_raw.txt").write_text(SAMPLE_CPUIDLE_RAW_BEFORE)
            (d / "after_piano_cpuidle_raw.txt").write_text(SAMPLE_CPUIDLE_RAW_AFTER)
            (d / "before_ktrace_wakes.txt").write_text("kext PianoWifi 100\n")
            (d / "after_ktrace_wakes.txt").write_text("kext PianoWifi 1100\n")
            (d / "before_ps.txt").write_text("PID %CPU TIME COMM\n123 10.0 00:10.00 WindowServer\n")
            (d / "after_ps.txt").write_text("PID %CPU TIME COMM\n123 10.0 00:11.50 WindowServer\n")

            before = load_fixture_bundle(d, "before_")
            after = load_fixture_bundle(d, "after_")
            report = build_report(before, after, [before.power, after.power], top_n=10)
            self.assertEqual(report["power_summary"]["load_mw_avg"], 5086.0)
            self.assertEqual(report["wake_sources"][0]["name"], "PianoWifi")
            self.assertAlmostEqual(report["wake_sources"][0]["rate_per_s"], 100.0)
            table = format_report_table(report)
            self.assertIn("PianoWifi", table)
            self.assertIn("WindowServer", table)

            out_json = d / "report.json"
            with contextlib.redirect_stdout(io.StringIO()):
                rc = cli_main(["sample", "--from-fixture", str(d), "--json", "--output", str(out_json)])
            self.assertEqual(rc, 0)
            loaded = json.loads(out_json.read_text())
            self.assertEqual(loaded["schema_version"], 1)

    def test_run_differential_toggle_dry_run_and_restore_on_exception(self) -> None:
        class FakeCollector:
            def __init__(self, fail_after: int = 0) -> None:
                self.calls = 0
                self.fail_after = fail_after

            def snapshot(self) -> RawBundle:
                self.calls += 1
                if self.fail_after and self.calls > self.fail_after:
                    raise RuntimeError("boom during toggled measurement")
                load = 5100.0 if self.calls <= 2 else 4800.0
                return RawBundle(
                    timestamp_s=float(self.calls),
                    power=PowerSample(float(self.calls), load_mw=load, battery_mw=-load),
                    cpuidle=CpuIdleSnapshot(is_raw=False),
                    wake_counts={},
                    processes=[],
                )

        spec = DEFAULT_TOGGLES["gpu_min_freq"]
        self.assertEqual(spec.apply_cmd, ("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=95"))
        self.assertEqual(spec.restore_cmd, ("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=70"))

        # 1. Dry-run default never executes toggle/restore commands
        executed = []
        res_dry = run_differential_toggle(
            FakeCollector(),
            spec,
            settle_s=0.0,
            measure_s=0.0,
            interval_s=0.1,
            apply_changes=False,
            exec_fn=lambda cmd: (executed.append(tuple(cmd)), 0)[1],
            read_fn=lambda _cmd: "42\n",
        )
        self.assertEqual(executed, [])
        self.assertIn("dry-run", res_dry.notes)
        self.assertIsNone(res_dry.toggled_load_mw)

        # 2. Apply reads pre-toggle value (42), applies 95, restores exact pre-toggle value (42)
        executed.clear()
        run_differential_toggle(
            FakeCollector(),
            spec,
            settle_s=0.0,
            measure_s=0.0,
            interval_s=0.1,
            apply_changes=True,
            exec_fn=lambda cmd: (executed.append(tuple(cmd)), 0)[1],
            read_fn=lambda _cmd: "42\n",
        )
        self.assertEqual(
            executed,
            [
                ("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=95"),
                ("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=42"),
            ],
        )

        # 3. Exception during toggled measurement STILL restores pre-toggle value in finally
        executed.clear()
        with self.assertRaises(RuntimeError):
            run_differential_toggle(
                FakeCollector(fail_after=1),
                spec,
                settle_s=0.0,
                measure_s=0.0,
                interval_s=0.1,
                apply_changes=True,
                exec_fn=lambda cmd: (executed.append(tuple(cmd)), 0)[1],
                read_fn=lambda _cmd: "35\n",
            )
        self.assertEqual(
            executed,
            [
                ("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=95"),
                ("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=35"),
            ],
        )

        # 4. Missing/invalid read_cmd falls back to default restore_cmd (70)
        executed.clear()
        run_differential_toggle(
            FakeCollector(),
            spec,
            settle_s=0.0,
            measure_s=0.0,
            interval_s=0.1,
            apply_changes=True,
            exec_fn=lambda cmd: (executed.append(tuple(cmd)), 0)[1],
            read_fn=lambda _cmd: None,
        )
        self.assertEqual(executed[-1], ("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=70"))


class AndroidBaselineTests(unittest.TestCase):
    def test_readonly_guard_blocks_mutations(self) -> None:
        for bad in (
            "echo 1 > /sys/class/kgsl/kgsl-3d0/force_clk_on",
            "settings put system peak_refresh_rate 60",
            "setprop debug.hwui.renderer skiagl",
            "svc wifi disable",
            "iw dev wlan0 set power_save on",
            "rm /data/local/tmp/x",
            "wm size 1080x2400",
        ):
            with self.assertRaises(ValueError, msg=bad):
                android_baseline.assert_readonly_command(bad)

        # Every built-in probe passes read-only verification
        for name, cmd in android_baseline.READONLY_PROBES.items():
            android_baseline.assert_readonly_command(cmd)

    def test_android_cpuidle_and_battery_parsers(self) -> None:
        b_txt = (
            "NODE:/sys/devices/system/cpu/cpu0/cpuidle/state0\n"
            "name=wfi\nusage=100\ntime=1000000\n"
            "NODE:/sys/devices/system/cpu/cpu0/cpuidle/state1\n"
            "name=rail-pc\nusage=50\ntime=5000000\n"
        )
        a_txt = (
            "NODE:/sys/devices/system/cpu/cpu0/cpuidle/state0\n"
            "name=wfi\nusage=120\ntime=2000000\n"
            "NODE:/sys/devices/system/cpu/cpu0/cpuidle/state1\n"
            "name=rail-pc\nusage=70\ntime=13000000\n"
        )
        before = android_baseline.parse_android_cpuidle(b_txt)
        after = android_baseline.parse_android_cpuidle(a_txt)
        delta = android_baseline.compute_android_idle_delta(before, after, window_s=10.0)
        self.assertAlmostEqual(delta["E"]["wfi"], 10.0)
        self.assertAlmostEqual(delta["E"]["rail-pc"], 80.0)

        batt = android_baseline.parse_android_battery(
            "/sys/class/power_supply/battery/capacity=80\n"
            "/sys/class/power_supply/battery/voltage_now=8000000\n"
            "/sys/class/power_supply/battery/current_now=-150000\n"
            "/sys/class/power_supply/battery/temp=315\n"
        )
        self.assertEqual(batt["voltage_mv"], 8000.0)
        self.assertEqual(batt["current_ma"], -150.0)
        self.assertEqual(batt["power_mw"], 1200.0)
        self.assertEqual(batt["temp_c"], 31.5)


if __name__ == "__main__":
    unittest.main()
