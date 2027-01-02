#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Strictly read-only Android M1 power baseline collector via adb.

Collects: cpuidle residency (with optional delta window), CPU freqs, DDR/LLCC
freqs and slices, ICC/BCM & RPMh sleep stats, GPU freq & IFPC, refresh rate,
Wi-Fi power-save status, CABC, battery V/I/P/temp, thermal zones, brightness.

SAFETY: Every remote shell command is validated against a read-only denylist
rejecting writes, output redirections (except /dev/null), settings/property
mutations, service toggles, and mutating utilities.
"""
from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
from pathlib import Path
import re
import subprocess
import sys
import time
from typing import Callable, Dict, List, Mapping, Optional, Sequence, Tuple

# Explicit denylist patterns rejecting mutations and unsafe shell primitives.
_FORBIDDEN_PATTERNS: Tuple[re.Pattern[str], ...] = (
    re.compile(r"(?:^|\s)[12]?>>?\s*/(?!dev/null(?:\s|\"|'|;|\)|\||$))"),   # output redirection to paths (except /dev/null)
    re.compile(r"\bsettings\s+(?:put|delete|reset)\b"),
    re.compile(r"\bsetprop\b"),
    re.compile(r"\bsetenforce\b"),
    re.compile(r"\bsysctl\s+-w\b"),
    re.compile(r"\bsvc\s+\S+\s+(?:enable|disable)\b"),
    re.compile(r"\bwm\s+(?:size|density|set|reset)\b"),
    re.compile(r"\biw\s+dev\s+\S+\s+set\b"),
    re.compile(r"\b(?:rm|mv|cp|dd|chmod|chown|mount|umount|reboot|stop|start|am|pm|su)\b"),
    re.compile(r"\btee\b"),
)


def assert_readonly_command(cmd: str) -> None:
    """Raise ValueError if a shell command string violates read-only policy."""
    for pat in _FORBIDDEN_PATTERNS:
        if pat.search(cmd):
            raise ValueError(f"refusing non-read-only adb command: {cmd!r}")


# Strictly read-only sysfs/debugfs/dumpsys probes for Android SM8635 (muyu).
READONLY_PROBES: Dict[str, str] = {
    "cpuidle": (
        "for d in /sys/devices/system/cpu/cpu[0-9]*/cpuidle/state[0-9]*; do "
        "[ -d \"$d\" ] || continue; "
        "echo \"NODE:$d\"; "
        "for f in name usage time desc; do "
        "[ -r \"$d/$f\" ] && echo \"$f=$(cat \"$d/$f\" 2>/dev/null)\"; "
        "done; done"
    ),
    "cpufreq": (
        "for f in /sys/devices/system/cpu/cpu[0-9]*/cpufreq/scaling_cur_freq; do "
        "[ -r \"$f\" ] && echo \"$f=$(cat \"$f\" 2>/dev/null)\"; done"
    ),
    "ddr_freq": (
        "for f in /sys/devices/system/cpu/bus_dcvs/DDR/cur_freq "
        "/sys/devices/system/cpu/bus_dcvs/DDR/*/cur_freq "
        "/sys/devices/system/cpu/bus_dcvs/DDR/hw_min_freq "
        "/sys/devices/system/cpu/bus_dcvs/DDR/hw_max_freq "
        "/sys/devices/system/cpu/bus_dcvs/DDRQOS/cur_freq "
        "/sys/devices/system/cpu/bus_dcvs/L3/cur_freq "
        "/sys/devices/system/cpu/bus_dcvs/L3/*/cur_freq "
        "/sys/class/devfreq/*ddr*/cur_freq /sys/class/devfreq/*llcc*/cur_freq "
        "/sys/class/devfreq/*soc*ddr*/cur_freq /sys/kernel/debug/clk/measure_only_mccc_clk/clk_rate; do "
        "[ -r \"$f\" ] && echo \"$f=$(cat \"$f\" 2>/dev/null)\"; done"
    ),
    "llcc_slices": (
        "for f in /sys/devices/system/cpu/bus_dcvs/LLCC/cur_freq "
        "/sys/devices/system/cpu/bus_dcvs/LLCC/*/cur_freq "
        "/sys/devices/system/cpu/bus_dcvs/LLCC/hw_min_freq "
        "/sys/devices/system/cpu/bus_dcvs/LLCC/hw_max_freq "
        "/sys/kernel/debug/llcc/* /sys/bus/platform/devices/*system-cache*/uevent; do "
        "[ -r \"$f\" ] && echo \"FILE:$f\" && head -n 40 \"$f\" 2>/dev/null; done"
    ),
    "icc_bcm_stats": (
        "for f in /sys/power/system_sleep/stats /sys/power/rpmh_stats/master_stats "
        "/sys/kernel/debug/qcom_stats /sys/kernel/debug/interconnect/interconnect_summary; do "
        "[ -r \"$f\" ] && echo \"FILE:$f\" && head -n 80 \"$f\" 2>/dev/null; done"
    ),
    "gpu_ifpc": (
        "for f in /sys/class/kgsl/kgsl-3d0/gpuclk /sys/class/kgsl/kgsl-3d0/clock_mhz "
        "/sys/class/kgsl/kgsl-3d0/gpu_busy_percentage /sys/class/kgsl/kgsl-3d0/min_pwrlevel "
        "/sys/class/kgsl/kgsl-3d0/max_pwrlevel /sys/class/kgsl/kgsl-3d0/default_pwrlevel "
        "/sys/class/kgsl/kgsl-3d0/idle_timer /sys/class/kgsl/kgsl-3d0/force_rail_on "
        "/sys/class/kgsl/kgsl-3d0/force_clk_on /sys/class/kgsl/kgsl-3d0/ifpc; do "
        "[ -r \"$f\" ] && echo \"$f=$(cat \"$f\" 2>/dev/null)\"; done"
    ),
    "refresh_rate": (
        "settings get system peak_refresh_rate; settings get system min_refresh_rate; "
        "dumpsys display | grep -iE 'mActiveMode|renderFrameRate|refreshRate=' | head -n 20"
    ),
    "wifi_ps": (
        "iw dev wlan0 get power_save 2>/dev/null; "
        "dumpsys wifi | grep -iE 'mWifiInfo|PowerSave|power_save|RSSI' | head -n 20"
    ),
    "cabc_brightness": (
        "settings get system screen_brightness; settings get system screen_brightness_mode; "
        "for f in /sys/class/backlight/*/brightness /sys/class/backlight/*/max_brightness "
        "/sys/class/backlight/*/actual_brightness /sys/class/drm/card0-DSI-1/*cabc*; do "
        "[ -r \"$f\" ] && echo \"$f=$(cat \"$f\" 2>/dev/null)\"; done; "
        "dumpsys display | grep -iE 'cabc|mScreenBrightnessSetting|Brightness=' | head -n 20"
    ),
    "battery": (
        "for f in /sys/class/power_supply/battery/capacity /sys/class/power_supply/battery/status "
        "/sys/class/power_supply/battery/voltage_now /sys/class/power_supply/battery/current_now "
        "/sys/class/power_supply/battery/power_now /sys/class/power_supply/battery/temp; do "
        "[ -r \"$f\" ] && echo \"$f=$(cat \"$f\" 2>/dev/null)\"; done; "
        "dumpsys battery"
    ),
    "thermal": (
        "for z in /sys/class/thermal/thermal_zone*; do "
        "[ -r \"$z/type\" ] && [ -r \"$z/temp\" ] && "
        "echo \"$(cat \"$z/type\" 2>/dev/null)=$(cat \"$z/temp\" 2>/dev/null)\"; done"
    ),
    "device_info": (
        "getprop ro.product.device; getprop ro.build.version.release; uname -r"
    ),
}

# Validate all built-in probes at import time.
for _probe_name, _probe_cmd in READONLY_PROBES.items():
    assert_readonly_command(_probe_cmd)


@dataclass(frozen=True)
class AndroidIdleState:
    cpu: int
    state: str
    name: str
    usage: int
    time_us: int


def parse_android_cpuidle(text: str) -> List[AndroidIdleState]:
    """Parse output of READONLY_PROBES['cpuidle']."""
    states: List[AndroidIdleState] = []
    cpu: Optional[int] = None
    state_id = ""
    fields: Dict[str, str] = {}

    def flush() -> None:
        if cpu is not None and state_id:
            states.append(
                AndroidIdleState(
                    cpu=cpu,
                    state=state_id,
                    name=fields.get("name", state_id),
                    usage=int(fields["usage"]) if fields.get("usage", "").isdigit() else 0,
                    time_us=int(fields["time"]) if fields.get("time", "").isdigit() else 0,
                )
            )

    for raw in text.splitlines():
        line = raw.strip()
        if line.startswith("NODE:"):
            flush()
            fields = {}
            m = re.search(r"/cpu(\d+)/cpuidle/(state\d+)", line)
            if m:
                cpu = int(m.group(1))
                state_id = m.group(2)
            else:
                cpu = None
                state_id = ""
        elif "=" in line:
            k, v = line.split("=", 1)
            fields[k.strip()] = v.strip()
    flush()
    return states


def compute_android_idle_delta(
    before: Sequence[AndroidIdleState],
    after: Sequence[AndroidIdleState],
    window_s: float,
) -> Dict[str, Dict[str, float]]:
    """Compute per-cluster mean residency % per state between two cpuidle snapshots."""
    if window_s <= 0:
        return {}
    b_map = {(s.cpu, s.name): s for s in before}
    window_us = window_s * 1_000_000.0
    by_cpu: Dict[int, Dict[str, float]] = {}
    for s in after:
        b = b_map.get((s.cpu, s.name))
        if b is None:
            continue
        dt_us = max(0, s.time_us - b.time_us)
        pct = min(100.0, (dt_us / window_us) * 100.0)
        by_cpu.setdefault(s.cpu, {})[s.name] = pct

    # Group by SM8635 clusters (0-2 E, 3-6 P, 7 X)
    out: Dict[str, Dict[str, float]] = {}
    for name, cpus in (("E", (0, 1, 2)), ("P", (3, 4, 5, 6)), ("X", (7,))):
        present = [by_cpu[c] for c in cpus if c in by_cpu]
        if not present:
            continue
        st_names = sorted({k for d in present for k in d})
        out[name] = {
            k: round(sum(d.get(k, 0.0) for d in present) / len(present), 2)
            for k in st_names
        }
    return out


def parse_android_battery(text: str) -> Dict[str, Optional[float]]:
    """Parse Android power_supply sysfs values (or dumpsys battery fallback) into mV, mA, mW, C, %."""
    kv: Dict[str, str] = {}
    ds: Dict[str, str] = {}
    for raw in text.splitlines():
        line = raw.strip()
        if "=" in line:
            k, v = line.split("=", 1)
            kv[k.rsplit("/", 1)[-1].strip()] = v.strip()
        elif ":" in line:
            k, v = line.split(":", 1)
            ds[k.strip().lower()] = v.strip()

    def num(key: str) -> Optional[float]:
        try:
            return float(kv[key]) if key in kv else None
        except ValueError:
            return None

    def ds_num(key: str) -> Optional[float]:
        try:
            return float(ds[key]) if key in ds else None
        except ValueError:
            return None

    v_uv = num("voltage_now")
    i_ua = num("current_now")
    p_uw = num("power_now")
    temp_deci = num("temp")
    if temp_deci is None:
        temp_deci = ds_num("temperature")
    cap = num("capacity")
    if cap is None:
        cap = ds_num("level")

    if v_uv is not None:
        voltage_mv: Optional[float] = round(v_uv / 1000.0, 1)
    else:
        voltage_mv = ds_num("voltage")
    current_ma = round(i_ua / 1000.0, 1) if i_ua is not None else None
    if p_uw is not None:
        power_mw: Optional[float] = round(abs(p_uw) / 1000.0, 1)
    elif voltage_mv is not None and current_ma is not None:
        power_mw = round(abs(voltage_mv * current_ma) / 1000.0, 1)
    else:
        power_mw = None

    return {
        "capacity_pct": cap,
        "voltage_mv": voltage_mv,
        "current_ma": current_ma,
        "power_mw": power_mw,
        "temp_c": round(temp_deci / 10.0, 1) if temp_deci is not None else None,
    }


AdbRunner = Callable[[str], str]


def make_adb_runner(device: Optional[str] = None, timeout_s: float = 15.0) -> AdbRunner:
    """Create a read-only `adb shell` runner."""
    base = ["adb"]
    if device:
        base += ["-s", device]

    def run(shell_cmd: str) -> str:
        assert_readonly_command(shell_cmd)
        proc = subprocess.run(
            [*base, "shell", shell_cmd],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            timeout=timeout_s,
            check=False,
        )
        return proc.stdout

    return run


def collect_android_baseline(
    runner: AdbRunner,
    window_s: float = 10.0,
) -> Dict[str, object]:
    """Run all read-only probes and return structured JSON baseline data."""
    raw: Dict[str, str] = {}
    idle_before = parse_android_cpuidle(runner(READONLY_PROBES["cpuidle"]))
    t0 = time.monotonic()
    for name, cmd in READONLY_PROBES.items():
        if name == "cpuidle":
            continue
        raw[name] = runner(cmd)
    elapsed = time.monotonic() - t0
    if elapsed < window_s:
        time.sleep(window_s - elapsed)
    idle_after_txt = runner(READONLY_PROBES["cpuidle"])
    total_window_s = time.monotonic() - t0
    idle_after = parse_android_cpuidle(idle_after_txt)
    raw["cpuidle"] = idle_after_txt

    battery = parse_android_battery(raw.get("battery", ""))
    idle_delta = compute_android_idle_delta(idle_before, idle_after, total_window_s)
    return {
        "schema_version": 1,
        "read_only": True,
        "window_s": round(total_window_s, 3),
        "battery": battery,
        "cpuidle_delta_pct": idle_delta,
        "cpuidle_after": [asdict(s) for s in idle_after],
        "raw": raw,
    }


def format_markdown_summary(data: Mapping[str, object]) -> str:
    """Format a compact Markdown snippet of the Android power baseline."""
    batt = data.get("battery", {})
    assert isinstance(batt, Mapping)
    lines = [
        f"### Android M1 Baseline (window={data.get('window_s')}s, read-only)",
        "",
        "| Metric | Value |",
        "|---|---|",
        f"| Battery power | {batt.get('power_mw', 'n/a')} mW |",
        f"| Voltage / Current | {batt.get('voltage_mv', 'n/a')} mV / {batt.get('current_ma', 'n/a')} mA |",
        f"| Battery SOC / Temp | {batt.get('capacity_pct', 'n/a')}% / {batt.get('temp_c', 'n/a')} °C |",
    ]
    idle = data.get("cpuidle_delta_pct", {})
    assert isinstance(idle, Mapping)
    for cluster, states in idle.items():
        st_str = ", ".join(f"{k}={v}%" for k, v in states.items())
        lines.append(f"| Cluster {cluster} cpuidle delta | {st_str} |")
    return "\n".join(lines)


def main(argv: Optional[Sequence[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        prog="android_baseline.py",
        description="Read-only Android M1 power baseline collector (adb shell).",
    )
    parser.add_argument("-s", "--device", help="adb target device selector.")
    parser.add_argument("--window", type=float, default=10.0, help="cpuidle delta window in seconds (default: 10).")
    parser.add_argument("--output", help="Write full JSON output to file.")
    parser.add_argument("--markdown", action="store_true", help="Print Markdown summary table.")
    parser.add_argument("--print-commands", action="store_true", help="Print read-only adb probe commands and exit (no adb call).")
    args = parser.parse_args(argv)

    if args.print_commands:
        for name, cmd in READONLY_PROBES.items():
            assert_readonly_command(cmd)
            print(f"# [{name}]\nadb shell '{cmd}'\n")
        return 0

    runner = make_adb_runner(device=args.device)
    data = collect_android_baseline(runner, window_s=args.window)
    if args.output:
        Path(args.output).write_text(json.dumps(data, indent=2) + "\n", encoding="utf-8")
    if args.markdown:
        print(format_markdown_summary(data))
    else:
        print(json.dumps(data, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
