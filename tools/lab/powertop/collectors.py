# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Live macOS telemetry collectors and guarded differential subsystem togglers."""
from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import subprocess
import time
from typing import Callable, Dict, List, Optional, Sequence, Tuple

from .models import (
    CpuIdleSnapshot,
    DiffResult,
    EnergyEstimate,
    PowerSample,
    ProcessSample,
    ResidencyDelta,
    WakeSource,
    compute_diff,
    compute_residency_delta,
    estimate_cluster_power_mw,
    estimate_process_energy,
    rank_wake_sources,
)
from .parsers import (
    merge_power_sample,
    parse_dmesg_wakes,
    parse_ioreg_backlight,
    parse_ioreg_interrupts,
    parse_ioreg_smart_battery,
    parse_ktrace_or_wake_log,
    parse_muyu_thermal,
    parse_piano_cpuidle,
    parse_piano_cpuidle_raw,
    parse_ps_processes,
    parse_top_idlew,
)

CommandRunner = Callable[[Sequence[str]], Optional[str]]


def default_runner(cmd: Sequence[str], timeout_s: float = 5.0) -> Optional[str]:
    """Run a read-only telemetry command; return stdout or None if unavailable."""
    try:
        res = subprocess.run(
            list(cmd),
            stdout=subprocess.PIPE,
            stderr=subprocess.DEVNULL,
            text=True,
            timeout=timeout_s,
            check=False,
        )
    except (OSError, subprocess.SubprocessError):
        return None
    return res.stdout if res.returncode == 0 else None


@dataclass
class RawBundle:
    """One raw snapshot of all system telemetry sources."""
    timestamp_s: float
    power: PowerSample
    cpuidle: CpuIdleSnapshot
    wake_counts: Dict[Tuple[str, str], int]
    processes: List[ProcessSample]


class SystemCollector:
    """Collects power, cpuidle residency, wakes, and process CPU stats on macOS."""

    def __init__(self, runner: Optional[CommandRunner] = None) -> None:
        self._run = runner or default_runner

    def snapshot(self) -> RawBundle:
        ts = time.monotonic()
        thermal_txt = self._run(["sysctl", "-n", "machdep.muyu_thermal"]) or ""
        thermal = parse_muyu_thermal(thermal_txt) if thermal_txt else {}

        batt_txt = self._run(["ioreg", "-r", "-c", "AppleSmartBattery", "-l"]) or ""
        battery = parse_ioreg_smart_battery(batt_txt) if batt_txt else {}

        bl_txt = self._run(["ioreg", "-r", "-c", "PianoBacklight", "-l"]) or ""
        if not bl_txt:
            bl_txt = self._run(["ioreg", "-r", "-c", "NativeGopDisplay", "-l"]) or ""
        backlight = parse_ioreg_backlight(bl_txt) if bl_txt else {}

        power = merge_power_sample(ts, thermal=thermal, battery=battery, backlight=backlight)

        idle_raw_txt = self._run(["sysctl", "-n", "machdep.piano_cpuidle_raw"])
        if idle_raw_txt and "freq_hz=" in idle_raw_txt:
            cpuidle = parse_piano_cpuidle_raw(idle_raw_txt)
        else:
            idle_txt = self._run(["sysctl", "-n", "machdep.piano_cpuidle"]) or ""
            cpuidle = parse_piano_cpuidle(idle_txt)

        wake_counts: Dict[Tuple[str, str], int] = {}
        ioreg_irq_txt = self._run(["ioreg", "-l", "-w", "0"]) or ""
        if ioreg_irq_txt:
            wake_counts.update(parse_ioreg_interrupts(ioreg_irq_txt))
        dmesg_txt = self._run(["dmesg"]) or ""
        if dmesg_txt:
            wake_counts.update(parse_dmesg_wakes(dmesg_txt))

        # Prefer `top` idlew when available; fall back to `ps`
        top_txt = self._run(["top", "-l", "1", "-n", "40", "-stats", "pid,command,cpu,time,idlew,csw"])
        if top_txt and "IDLEW" in top_txt.upper():
            procs = parse_top_idlew(top_txt)
        else:
            ps_txt = self._run(["ps", "-Ao", "pid,pcpu,cputime,comm"]) or ""
            procs = parse_ps_processes(ps_txt)

        return RawBundle(
            timestamp_s=ts,
            power=power,
            cpuidle=cpuidle,
            wake_counts=wake_counts,
            processes=procs,
        )


def load_fixture_bundle(directory: Path, prefix: str = "") -> RawBundle:
    """Load a RawBundle from text fixtures in `directory` (prefix e.g. 'before_')."""
    def read(name: str) -> str:
        p = directory / f"{prefix}{name}"
        return p.read_text(encoding="utf-8") if p.is_file() else ""

    ts_txt = read("timestamp.txt").strip()
    ts = float(ts_txt) if ts_txt else 0.0
    thermal = parse_muyu_thermal(read("muyu_thermal.txt"))
    battery = parse_ioreg_smart_battery(read("smart_battery.txt"))
    backlight = parse_ioreg_backlight(read("backlight.txt"))
    power = merge_power_sample(ts, thermal=thermal, battery=battery, backlight=backlight)

    raw_idle = read("piano_cpuidle_raw.txt")
    if raw_idle and "freq_hz=" in raw_idle:
        cpuidle = parse_piano_cpuidle_raw(raw_idle)
    else:
        cpuidle = parse_piano_cpuidle(read("piano_cpuidle.txt"))

    wake_counts: Dict[Tuple[str, str], int] = {}
    wake_counts.update(parse_ioreg_interrupts(read("ioreg_irq.txt")))
    wake_counts.update(parse_dmesg_wakes(read("dmesg.txt")))
    wake_counts.update(parse_ktrace_or_wake_log(read("ktrace_wakes.txt")))

    top_txt = read("top.txt")
    if top_txt:
        procs = parse_top_idlew(top_txt)
    else:
        procs = parse_ps_processes(read("ps.txt"))

    return RawBundle(
        timestamp_s=ts,
        power=power,
        cpuidle=cpuidle,
        wake_counts=wake_counts,
        processes=procs,
    )


def build_report(
    before: RawBundle,
    after: RawBundle,
    samples: Sequence[PowerSample],
    top_n: int = 15,
) -> Dict[str, object]:
    """Build a complete JSON-serializable powertop attribution report."""
    window_s = max(0.0, after.timestamp_s - before.timestamp_s)
    residency = compute_residency_delta(before.cpuidle, after.cpuidle)
    if window_s <= 0 and residency.window_s > 0:
        window_s = residency.window_s

    # Combine wake counts from external sources + per-CPU raw timer/ipi/short_wfi counters
    before_wakes = dict(before.wake_counts)
    after_wakes = dict(after.wake_counts)
    for cpu, c in before.cpuidle.cores.items():
        if c.ready:
            before_wakes.setdefault(("timer", f"cpu{cpu}:timer"), c.timer_cnt)
            before_wakes.setdefault(("irq", f"cpu{cpu}:ipi"), c.ipi_cnt)
            before_wakes.setdefault(("timer", f"cpu{cpu}:short_wfi"), c.short_wfi)
    for cpu, c in after.cpuidle.cores.items():
        if c.ready:
            after_wakes.setdefault(("timer", f"cpu{cpu}:timer"), c.timer_cnt)
            after_wakes.setdefault(("irq", f"cpu{cpu}:ipi"), c.ipi_cnt)
            after_wakes.setdefault(("timer", f"cpu{cpu}:short_wfi"), c.short_wfi)

    # Also fold per-process idle_wakes into wake ranking when present
    for p in before.processes:
        if p.idle_wakes is not None:
            before_wakes.setdefault(("process", f"{p.name}[{p.pid}]"), p.idle_wakes)
    for p in after.processes:
        if p.idle_wakes is not None:
            after_wakes.setdefault(("process", f"{p.name}[{p.pid}]"), p.idle_wakes)

    wakes: List[WakeSource] = rank_wake_sources(before_wakes, after_wakes, window_s, limit=top_n)
    energy: List[EnergyEstimate] = estimate_process_energy(
        before.processes,
        after.processes,
        window_s,
        live_mhz=after.power.live_mhz,
        residency=residency,
        limit=top_n,
    )
    cluster_power = estimate_cluster_power_mw(residency, after.power.live_mhz)

    def avg_field(attr: str) -> Optional[float]:
        vals = [getattr(s, attr) for s in samples if getattr(s, attr) is not None]
        return round(sum(vals) / len(vals), 2) if vals else None

    return {
        "schema_version": 1,
        "window_s": round(window_s, 3),
        "sample_count": len(samples),
        "power_summary": {
            "load_mw_avg": avg_field("load_mw"),
            "battery_mw_avg": avg_field("battery_mw"),
            "voltage_mv_avg": avg_field("voltage_mv"),
            "current_ma_avg": avg_field("current_ma"),
            "soc_c_avg": round(avg_field("soc_deci_c") / 10.0, 1) if avg_field("soc_deci_c") is not None else None,
            "cpu_c_avg": round(avg_field("cpu_deci_c") / 10.0, 1) if avg_field("cpu_deci_c") is not None else None,
            "gpu_c_avg": round(avg_field("gpu_deci_c") / 10.0, 1) if avg_field("gpu_deci_c") is not None else None,
            "battery_c_avg": round(avg_field("battery_deci_c") / 10.0, 1) if avg_field("battery_deci_c") is not None else None,
            "brightness_nits": after.power.brightness_nits,
            "brightness_level": after.power.brightness_level,
            "refresh_hz": after.power.refresh_hz,
            "percent": after.power.percent,
            "ac": after.power.ac,
            "profile": after.power.profile,
            "live_mhz": after.power.live_mhz,
            "request_mhz": after.power.request_mhz,
            "busy_pct": after.power.busy_pct,
        },
        "residency": residency.to_dict(),
        "wake_sources": [w.to_dict() for w in wakes],
        "energy_model": {
            "note": "SM8635 OPP voltage-anchored dynamic+leakage estimates (pending M1/CP1 calibration)",
            "cluster_est_mw": cluster_power,
            "top_processes": [e.to_dict() for e in energy],
        },
        "samples": [s.to_dict() for s in samples],
    }


@dataclass(frozen=True)
class ToggleSpec:
    """Commands to disable/restore a subsystem for differential power tests."""
    subsystem: str
    action: str
    apply_cmd: Tuple[str, ...]
    restore_cmd: Tuple[str, ...]
    description: str
    read_cmd: Optional[Tuple[str, ...]] = None
    restore_key_prefix: Optional[str] = None


# Default differential toggle commands (only executed when --apply is explicitly passed)
DEFAULT_TOGGLES: Dict[str, ToggleSpec] = {
    "wifi": ToggleSpec(
        subsystem="wifi",
        action="off",
        apply_cmd=("networksetup", "-setairportpower", "en0", "off"),
        restore_cmd=("networksetup", "-setairportpower", "en0", "on"),
        description="Toggle Wi-Fi radio off/on (en0)",
    ),
    "bt": ToggleSpec(
        subsystem="bt",
        action="off",
        apply_cmd=("blueutil", "--power", "0"),
        restore_cmd=("blueutil", "--power", "1"),
        description="Toggle Bluetooth radio off/on (requires blueutil)",
    ),
    "refresh_rate": ToggleSpec(
        subsystem="refresh_rate",
        action="60Hz",
        apply_cmd=("sysctl", "-w", "machdep.piano_dpu_refresh_hz=60"),
        restore_cmd=("sysctl", "-w", "machdep.piano_dpu_refresh_hz=120"),
        description="Switch panel refresh rate 120 Hz -> 60 Hz (if sysctl exported)",
    ),
    "gpu_min_freq": ToggleSpec(
        subsystem="gpu_min_freq",
        action="min",
        apply_cmd=("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=95"),
        restore_cmd=("sysctl", "-w", "machdep.muyu_gpu_turbo_busy_pct=70"),
        description="Raise GPU turbo busy threshold to 95 (range 30..95); restores pre-toggle value (fallback 70)",
        read_cmd=("sysctl", "-n", "machdep.muyu_gpu_turbo_busy_pct"),
        restore_key_prefix="machdep.muyu_gpu_turbo_busy_pct=",
    ),
}


def run_differential_toggle(
    collector: SystemCollector,
    spec: ToggleSpec,
    settle_s: float,
    measure_s: float,
    interval_s: float,
    apply_changes: bool = False,
    exec_fn: Optional[Callable[[Sequence[str]], int]] = None,
    read_fn: Optional[CommandRunner] = None,
) -> DiffResult:
    """Measure power & wake delta across a single subsystem toggle with guaranteed restore."""
    def collect_window() -> Tuple[RawBundle, RawBundle, List[PowerSample]]:
        samples: List[PowerSample] = []
        before = collector.snapshot()
        samples.append(before.power)
        after = before
        deadline = time.monotonic() + max(0.0, measure_s)
        while time.monotonic() < deadline:
            time.sleep(min(interval_s, max(0.05, deadline - time.monotonic())))
            snap = collector.snapshot()
            samples.append(snap.power)
            after = snap
        return before, after, samples

    def _default_exec(cmd: Sequence[str]) -> int:
        try:
            return subprocess.run(list(cmd), timeout=10.0, check=False).returncode
        except subprocess.TimeoutExpired:
            return -1
        except (OSError, subprocess.SubprocessError):
            return 127

    run_cmd = exec_fn or _default_exec
    run_read = read_fn or default_runner

    b_before, b_after, b_samples = collect_window()
    b_res: ResidencyDelta = compute_residency_delta(b_before.cpuidle, b_after.cpuidle)
    b_wakes = rank_wake_sources(b_before.wake_counts, b_after.wake_counts, max(0.001, b_after.timestamp_s - b_before.timestamp_s))

    notes = ""
    if not apply_changes:
        return compute_diff(
            subsystem=spec.subsystem,
            action=spec.action,
            baseline_samples=b_samples,
            toggled_samples=[],
            baseline_wakes=b_wakes,
            toggled_wakes=[],
            baseline_deep_idle_pct=b_res.mean_deep_idle_pct,
            toggled_deep_idle_pct=None,
            notes=f"dry-run: would run `{' '.join(spec.apply_cmd)}` and restore with `{' '.join(spec.restore_cmd)}`",
        )

    restore_cmd = spec.restore_cmd
    if spec.read_cmd and spec.restore_key_prefix:
        prev_raw = run_read(spec.read_cmd)
        if prev_raw is not None:
            prev_val = prev_raw.strip()
            if prev_val.isdigit():
                restore_cmd = ("sysctl", "-w", f"{spec.restore_key_prefix}{prev_val}")

    applied = False
    t_samples: List[PowerSample] = []
    t_wakes: List[WakeSource] = []
    t_deep: Optional[float] = None
    try:
        rc = run_cmd(spec.apply_cmd)
        if rc == -1:
            # Timed out during apply: best-effort restore in finally.
            applied = True
            notes = f"toggle command timed out: {' '.join(spec.apply_cmd)}"
        elif rc != 0:
            notes = f"toggle command failed (exit={rc}): {' '.join(spec.apply_cmd)}"
        else:
            applied = True
            if settle_s > 0:
                time.sleep(settle_s)
            t_before, t_after, t_samples = collect_window()
            t_res = compute_residency_delta(t_before.cpuidle, t_after.cpuidle)
            t_wakes = rank_wake_sources(t_before.wake_counts, t_after.wake_counts, max(0.001, t_after.timestamp_s - t_before.timestamp_s))
            t_deep = t_res.mean_deep_idle_pct
    finally:
        if applied:
            rrc = run_cmd(restore_cmd)
            if rrc != 0:
                notes = (notes + "; " if notes else "") + f"restore failed (exit={rrc}): {' '.join(restore_cmd)}"
            elif settle_s > 0:
                time.sleep(min(settle_s, 1.0))

    return compute_diff(
        subsystem=spec.subsystem,
        action=spec.action,
        baseline_samples=b_samples,
        toggled_samples=t_samples,
        baseline_wakes=b_wakes,
        toggled_wakes=t_wakes,
        baseline_deep_idle_pct=b_res.mean_deep_idle_pct,
        toggled_deep_idle_pct=t_deep,
        notes=notes,
    )
