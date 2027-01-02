# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Parsers for macOS sysctl, IORegistry, dmesg, top, and ps telemetry."""
from __future__ import annotations

import re
from typing import Dict, List, Optional, Tuple

from .models import (
    CpuCoreIdle,
    CpuIdleSnapshot,
    CpuIdleState,
    PowerSample,
    ProcessSample,
)

_SENTINEL_INVALID_TEMP = -2049


def _int_or_none(value: str) -> Optional[int]:
    try:
        return int(value)
    except (TypeError, ValueError):
        return None


def _float_or_none(value: str) -> Optional[float]:
    try:
        return float(value)
    except (TypeError, ValueError):
        return None


def _to_signed_int64(raw: int) -> int:
    if raw >= (1 << 63):
        return raw - (1 << 64)
    return raw


def parse_muyu_thermal(text: str) -> Dict[str, object]:
    """Parse `sysctl -n machdep.muyu_thermal` key=value snapshot string."""
    out: Dict[str, object] = {}
    kv: Dict[str, str] = {}
    for token in text.strip().split():
        if "=" in token:
            k, v = token.split("=", 1)
            kv[k] = v

    for key in ("ms", "sample_ms", "valid", "stage", "band", "gpuCap", "critical", "shutdown", "fallback", "gov", "busy_valid"):
        if key in kv:
            iv = _int_or_none(kv[key])
            if iv is not None:
                out[key] = iv

    for key in ("soc", "cpu", "gpu", "video", "ddr", "camera", "modem", "aoss", "battery", "pmic"):
        if key in kv:
            iv = _int_or_none(kv[key])
            if iv is not None and iv != _SENTINEL_INVALID_TEMP:
                out[f"{key}_deci_c"] = iv

    if "profile" in kv:
        out["profile"] = kv["profile"]
    if "ac" in kv:
        ac_v = _int_or_none(kv["ac"])
        out["ac"] = None if ac_v in (None, -1) else bool(ac_v)
    if "percent" in kv:
        pct = _int_or_none(kv["percent"])
        out["percent"] = None if pct in (None, -1) else pct
    if "load_mW" in kv:
        lv = _int_or_none(kv["load_mW"])
        if lv is not None:
            out["load_mw"] = float(lv)
    if "battery_mW" in kv:
        bv = _int_or_none(kv["battery_mW"])
        if bv is not None:
            out["battery_mw"] = float(bv)

    for src, dst in (("live_MHz", "live_mhz"), ("request_MHz", "request_mhz"), ("busy_pct", "busy_pct")):
        if src in kv:
            parts = kv[src].split("/")
            if len(parts) == 3:
                vals = [_int_or_none(p) for p in parts]
                if all(v is not None for v in vals):
                    out[dst] = {"E": vals[0], "P": vals[1], "X": vals[2]}

    return out


def parse_ioreg_smart_battery(text: str) -> Dict[str, object]:
    """Parse `ioreg -r -c AppleSmartBattery -l` output."""
    out: Dict[str, object] = {}

    def match_int(key: str) -> Optional[int]:
        m = re.search(rf'"{re.escape(key)}"\s*=\s*(-?\d+)', text)
        return int(m.group(1)) if m else None

    voltage = match_int("Voltage")
    if voltage is not None:
        out["voltage_mv"] = float(voltage)

    amperage = match_int("InstantAmperage")
    if amperage is None:
        amperage = match_int("Amperage")
    if amperage is not None:
        out["current_ma"] = float(_to_signed_int64(amperage))

    temp_centi = match_int("Temperature")
    if temp_centi is not None:
        out["battery_deci_c"] = round(temp_centi / 10)

    cap = match_int("CurrentCapacity")
    if cap is not None:
        out["percent"] = cap

    m_ext = re.search(r'"ExternalConnected"\s*=\s*(Yes|No|true|false)', text, re.I)
    if m_ext:
        out["ac"] = m_ext.group(1).lower() in ("yes", "true")

    # PowerTelemetryData dictionary (published by MuyuPowerSource.cpp)
    m_tel = re.search(r'"PowerTelemetryData"\s*=\s*\{([^}]*)\}', text, re.S)
    if m_tel:
        tel = m_tel.group(1)
        for src, dst in (
            ("SystemLoad", "load_mw"),
            ("BatteryPower", "battery_mw"),
            ("SystemPowerIn", "system_power_in_mw"),
            ("SystemVoltageIn", "system_voltage_in_mv"),
            ("SystemCurrentIn", "system_current_in_ma"),
        ):
            mt = re.search(rf'"{src}"\s*=\s*(-?\d+)', tel)
            if mt:
                out[dst] = float(_to_signed_int64(int(mt.group(1))))

    return out


def parse_ioreg_backlight(text: str) -> Dict[str, Optional[float]]:
    """Extract brightness level / nits from ioreg output if published."""
    nits: Optional[float] = None
    level: Optional[float] = None
    for pat in (r'"BrightnessNits"\s*=\s*([\d.]+)', r'"DisplayBrightnessNits"\s*=\s*([\d.]+)', r'"nits"\s*=\s*([\d.]+)'):
        m = re.search(pat, text, re.I)
        if m:
            nits = _float_or_none(m.group(1))
            break
    for pat in (
        r'"DisplayBrightness"\s*=\s*([\d.]+)',
        r'"Brightness"\s*=\s*([\d.]+)',
        r'"IODisplayParameters".*?"brightness"\s*=\s*\{[^}]*"value"\s*=\s*(\d+)',
        r'"BrightnessLevel"\s*=\s*(\d+)',
    ):
        m = re.search(pat, text, re.I | re.S)
        if m:
            level = _float_or_none(m.group(1))
            break
    return {"brightness_nits": nits, "brightness_level": level}


def merge_power_sample(
    timestamp_s: float,
    thermal: Optional[Dict[str, object]] = None,
    battery: Optional[Dict[str, object]] = None,
    backlight: Optional[Dict[str, Optional[float]]] = None,
    refresh_hz: Optional[float] = None,
) -> PowerSample:
    """Merge parsed thermal, battery, and display dicts into one PowerSample."""
    t = thermal or {}
    b = battery or {}
    bl = backlight or {}

    load_mw = b.get("load_mw") if b.get("load_mw") is not None else t.get("load_mw")
    battery_mw = b.get("battery_mw") if b.get("battery_mw") is not None else t.get("battery_mw")
    voltage_mv = b.get("voltage_mv")
    current_ma = b.get("current_ma")
    # Fallback power estimate from V * I when BatteryPower is absent
    if battery_mw is None and isinstance(voltage_mv, (int, float)) and isinstance(current_ma, (int, float)):
        battery_mw = round((voltage_mv * current_ma) / 1000.0, 2)

    notes: List[str] = []
    if load_mw is None:
        notes.append("load_mW unavailable")
    if bl.get("brightness_nits") is None and bl.get("brightness_level") is None:
        notes.append("brightness unavailable")

    return PowerSample(
        timestamp_s=timestamp_s,
        load_mw=float(load_mw) if isinstance(load_mw, (int, float)) else None,
        battery_mw=float(battery_mw) if isinstance(battery_mw, (int, float)) else None,
        system_power_in_mw=float(b["system_power_in_mw"]) if isinstance(b.get("system_power_in_mw"), (int, float)) else None,
        voltage_mv=float(voltage_mv) if isinstance(voltage_mv, (int, float)) else None,
        current_ma=float(current_ma) if isinstance(current_ma, (int, float)) else None,
        percent=int(b["percent"]) if isinstance(b.get("percent"), int) else (int(t["percent"]) if isinstance(t.get("percent"), int) else None),
        ac=bool(b["ac"]) if isinstance(b.get("ac"), bool) else (t.get("ac") if isinstance(t.get("ac"), bool) else None),
        soc_deci_c=t.get("soc_deci_c") if isinstance(t.get("soc_deci_c"), int) else None,
        cpu_deci_c=t.get("cpu_deci_c") if isinstance(t.get("cpu_deci_c"), int) else None,
        gpu_deci_c=t.get("gpu_deci_c") if isinstance(t.get("gpu_deci_c"), int) else None,
        battery_deci_c=b.get("battery_deci_c") if isinstance(b.get("battery_deci_c"), int) else (t.get("battery_deci_c") if isinstance(t.get("battery_deci_c"), int) else None),
        pmic_deci_c=t.get("pmic_deci_c") if isinstance(t.get("pmic_deci_c"), int) else None,
        brightness_nits=bl.get("brightness_nits"),
        brightness_level=bl.get("brightness_level"),
        refresh_hz=refresh_hz,
        live_mhz=dict(t.get("live_mhz", {})) if isinstance(t.get("live_mhz"), dict) else {},
        request_mhz=dict(t.get("request_mhz", {})) if isinstance(t.get("request_mhz"), dict) else {},
        busy_pct=dict(t.get("busy_pct", {})) if isinstance(t.get("busy_pct"), dict) else {},
        profile=str(t["profile"]) if "profile" in t else None,
        source_notes=notes,
    )


def parse_piano_cpuidle_raw(text: str) -> CpuIdleSnapshot:
    """Parse `sysctl -n machdep.piano_cpuidle_raw` into a CpuIdleSnapshot."""
    snap = CpuIdleSnapshot(is_raw=True)
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line == "not built":
            continue
        if line.startswith("freq_hz="):
            for tok in line.split():
                if "=" not in tok:
                    continue
                k, v = tok.split("=", 1)
                if k == "freq_hz":
                    snap.freq_hz = int(v)
                elif k == "now_ticks":
                    snap.now_ticks = int(v)
                elif k == "now_ns":
                    snap.now_ns = int(v)
                elif k == "level":
                    snap.level = int(v)
                elif k == "max":
                    snap.max_level = int(v)
                elif k == "mode":
                    snap.mode = v
        elif line.startswith("cpu="):
            tokens = line.split()
            cpu_id = int(tokens[0].split("=", 1)[1])
            core = CpuCoreIdle(cpu=cpu_id)
            cur_state: Optional[CpuIdleState] = None
            for tok in tokens[1:]:
                if "=" not in tok:
                    continue
                k, v = tok.split("=", 1)
                if k == "ready":
                    core.ready = (v == "1")
                elif k == "state":
                    cur_state = CpuIdleState(name=v)
                    core.states[v] = cur_state
                elif k == "entries" and cur_state is not None:
                    cur_state.entries = int(v)
                elif k == "ticks" and cur_state is not None:
                    cur_state.ticks = int(v)
                elif k == "ns" and cur_state is not None:
                    cur_state.residency_ns = int(v)
                elif k == "rejected" and cur_state is not None:
                    cur_state.rejected = int(v)
                elif k == "denied" and cur_state is not None:
                    cur_state.denied = int(v)
                elif k == "short_wfi":
                    core.short_wfi = int(v)
                elif k == "timer":
                    core.timer_cnt = int(v)
                elif k == "ipi":
                    core.ipi_cnt = int(v)
                elif k == "reset_resumes":
                    core.reset_resumes = int(v)
                elif k == "inflight_ns":
                    core.inflight_ns = int(v)
            core.denied_total = sum(s.denied for s in core.states.values())
            core.rejected_total = sum(s.rejected for s in core.states.values())
            snap.cores[cpu_id] = core
    return snap


_LEGACY_CPU_RE = re.compile(r"^cpu(\d+)\s+(.*)$")
_LEGACY_STATE_RE = re.compile(
    r"state\s+(\S+)\s+entries\s+(\d+)\s+residency\s+(\d+(?:\.\d+)?)%"
)
_LEGACY_META_RE = re.compile(r"denied\s+(\d+),\s*rejected\s+(\d+)")
_LEGACY_RESET_RE = re.compile(r"(\d+)\s+through the reset vector")


def parse_piano_cpuidle(text: str) -> CpuIdleSnapshot:
    """Fallback parser for legacy `sysctl -n machdep.piano_cpuidle` output."""
    snap = CpuIdleSnapshot(is_raw=False)
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("level "):
            m = re.match(r"level\s+(\d+)\s+of\s+(\d+),\s+([A-Za-z-]+)\s+mode", line)
            if m:
                snap.level = int(m.group(1))
                snap.max_level = int(m.group(2))
                snap.mode = m.group(3)
            continue
        mc = _LEGACY_CPU_RE.match(line)
        if not mc:
            continue
        cpu_id = int(mc.group(1))
        rest = mc.group(2)
        if "not idle yet" in rest:
            snap.cores[cpu_id] = CpuCoreIdle(cpu=cpu_id, ready=False)
            continue
        core = CpuCoreIdle(cpu=cpu_id, ready=True)
        for ms in _LEGACY_STATE_RE.finditer(rest):
            st_name = ms.group(1)
            core.states[st_name] = CpuIdleState(
                name=st_name,
                entries=int(ms.group(2)),
                legacy_residency_pct=float(ms.group(3)),
            )
        mm = _LEGACY_META_RE.search(rest)
        if mm:
            core.denied_total = int(mm.group(1))
            core.rejected_total = int(mm.group(2))
        mr = _LEGACY_RESET_RE.search(rest)
        if mr:
            core.reset_resumes = int(mr.group(1))
        snap.cores[cpu_id] = core
    return snap


_DMESG_WAKE_RE = re.compile(r"piano-cpuidle:\s+wakeups c0\.\.7\(t/i/sw\):\s+(.*)")
_DMESG_CPU_WAKE_RE = re.compile(r"(\d+)\((\d+)/(\d+)/(\d+)\)")
_DMESG_SIGP_RE = re.compile(r"piano-cpuidle:\s+sigp\s+(.*)")


def parse_dmesg_wakes(text: str) -> Dict[Tuple[str, str], int]:
    """Parse latest piano-cpuidle wakeup and SIGP counters from kernel log text."""
    counts: Dict[Tuple[str, str], int] = {}
    last_wake = None
    last_sigp = None
    for line in text.splitlines():
        mw = _DMESG_WAKE_RE.search(line)
        if mw:
            last_wake = mw.group(1)
        ms = _DMESG_SIGP_RE.search(line)
        if ms:
            last_sigp = ms.group(1)
    if last_wake:
        for m in _DMESG_CPU_WAKE_RE.finditer(last_wake):
            cpu, tmr, ipi, swfi = m.groups()
            counts[("timer", f"cpu{cpu}:timer")] = int(tmr)
            counts[("irq", f"cpu{cpu}:ipi")] = int(ipi)
            counts[("timer", f"cpu{cpu}:short_wfi")] = int(swfi)
    if last_sigp:
        for tok in last_sigp.split():
            if "=" in tok:
                k, v = tok.split("=", 1)
                iv = _int_or_none(v)
                if iv is not None:
                    counts[("sigp", f"sigp:{k}")] = iv
    return counts


def parse_ioreg_interrupts(text: str) -> Dict[Tuple[str, str], int]:
    """Parse per-kext / per-IRQ interrupt counts from ioreg output.

    Supports both driver-published properties such as `InterruptCount` /
    `IODeviceInterruptCount` and `IOInterruptSpecifiers` blocks under named
    kext classes (`+-o FooDriver  <class ...>`).
    """
    counts: Dict[Tuple[str, str], int] = {}
    current_name: Optional[str] = None
    for line in text.splitlines():
        mo = re.search(r"\+-o\s+([^\s<]+)\s+<class\s+([^,>]+)", line)
        if mo:
            obj_name, cls_name = mo.group(1), mo.group(2)
            current_name = cls_name if cls_name != "IOService" else obj_name
            continue
        if current_name is None:
            continue
        m_cnt = re.search(
            r'"(?:InterruptCount|IODeviceInterruptCount|IrqCount|WakeCount)"\s*=\s*(\d+)',
            line,
        )
        if m_cnt:
            key = ("kext", current_name)
            counts[key] = counts.get(key, 0) + int(m_cnt.group(1))
        m_irq = re.search(r'"IRQ(\d+)Count"\s*=\s*(\d+)', line)
        if m_irq:
            key = ("irq", f"{current_name}:irq{m_irq.group(1)}")
            counts[key] = counts.get(key, 0) + int(m_irq.group(2))
    return counts


def parse_ktrace_or_wake_log(text: str) -> Dict[Tuple[str, str], int]:
    """Parse powertop/ktrace-style lines: `<kind> <name> <count>` or `kext=... irq=... wakes=...`."""
    counts: Dict[Tuple[str, str], int] = {}
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith("#"):
            continue
        m_kv = re.search(r"\b(kext|irq|timer|sigp|process)=(\S+)\s+(?:wakes|count)=(\d+)", line)
        if m_kv:
            key = (m_kv.group(1), m_kv.group(2))
            counts[key] = counts.get(key, 0) + int(m_kv.group(3))
            continue
        parts = line.split()
        if len(parts) == 3 and parts[0] in ("kext", "irq", "timer", "sigp", "process") and parts[2].isdigit():
            key = (parts[0], parts[1])
            counts[key] = counts.get(key, 0) + int(parts[2])
    return counts


def parse_ps_cputime(text: str) -> float:
    """Parse ps TIME column (`MM:SS.xx`, `HH:MM:SS`, or `D-HH:MM:SS`) into seconds."""
    s = text.strip()
    days = 0
    if "-" in s:
        d_part, s = s.split("-", 1)
        days = int(d_part)
    parts = s.split(":")
    if len(parts) == 2:
        mins, secs = int(parts[0]), float(parts[1])
        return days * 86400.0 + mins * 60.0 + secs
    if len(parts) == 3:
        hrs, mins, secs = int(parts[0]), int(parts[1]), float(parts[2])
        return days * 86400.0 + hrs * 3600.0 + mins * 60.0 + secs
    return float(s)


def parse_ps_processes(text: str) -> List[ProcessSample]:
    """Parse `ps -Ao pid,pcpu,cputime,comm` output."""
    procs: List[ProcessSample] = []
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.upper().startswith("PID"):
            continue
        parts = line.split(None, 3)
        if len(parts) < 4:
            continue
        pid = _int_or_none(parts[0])
        pcpu = _float_or_none(parts[1])
        if pid is None or pcpu is None:
            continue
        try:
            cputime_s = parse_ps_cputime(parts[2])
        except ValueError:
            continue
        comm = parts[3].rsplit("/", 1)[-1]
        procs.append(ProcessSample(pid=pid, name=comm, cpu_time_s=cputime_s, cpu_pct=pcpu))
    return procs


def _parse_human_count(token: str) -> Optional[int]:
    t = token.strip().rstrip("+")
    if not t or t == "-":
        return None
    mult = 1
    if t[-1] in ("K", "k"):
        mult = 1_000
        t = t[:-1]
    elif t[-1] in ("M", "m"):
        mult = 1_000_000
        t = t[:-1]
    val = _float_or_none(t)
    return int(round(val * mult)) if val is not None else None


def parse_top_idlew(text: str) -> List[ProcessSample]:
    """Parse `top -l 2 -n 30 -stats pid,command,cpu,time,idlew,csw` (uses final sample block)."""
    blocks = re.split(r"(?=^Processes:\s)", text, flags=re.M)
    block = blocks[-1] if blocks else text
    in_table = False
    procs: List[ProcessSample] = []
    for raw_line in block.splitlines():
        line = raw_line.strip()
        if not line:
            continue
        if line.startswith("PID") and "COMMAND" in line:
            in_table = True
            continue
        if not in_table:
            continue
        parts = line.split()
        if len(parts) < 5:
            continue
        pid = _int_or_none(parts[0])
        if pid is None:
            continue
        csw = _parse_human_count(parts[-1])
        idlew = _parse_human_count(parts[-2])
        time_tok = parts[-3]
        cpu_pct = _float_or_none(parts[-4]) or 0.0
        name = " ".join(parts[1:-4])
        try:
            cputime_s = parse_ps_cputime(time_tok)
        except ValueError:
            cputime_s = 0.0
        procs.append(
            ProcessSample(
                pid=pid,
                name=name,
                cpu_time_s=cputime_s,
                cpu_pct=cpu_pct,
                idle_wakes=idlew,
                csw=csw,
            )
        )
    return procs
