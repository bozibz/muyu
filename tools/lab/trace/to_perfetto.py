#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Convert FrameTrace ETR1 rings, thermal-series.txt, ktrace/kdebug text, and CA signposts
into Perfetto-compatible Chrome Trace Event JSON with automatic per-frame jank classification.
"""
from __future__ import annotations

import argparse
import bisect
import json
from pathlib import Path
import re
import struct
import sys
from typing import Any

ERHAI_TRACE_MAGIC = 0x31525445
ERHAI_TRACE_VERSION = 1

# Event kinds from drivers/soc/frametrace/FrameTrace.h
GPU_KINDS: dict[int, str] = {
    1: "GpuSubmit",
    2: "GpuRetire",
    3: "GpuFreq",
    4: "GpuIrq",
    5: "GpuRetireWork",
    6: "GpuSubmitState",
    7: "GpuDeadline",
    8: "GpuIdleExit",
    9: "GpuDisplayHold",
    10: "GpuHwSpan",
    11: "GpuCap",
}

DISP_KINDS: dict[int, str] = {
    16: "SwapSubmit",
    17: "SwapProgram",
    18: "FenceDone",
    19: "FlipRequest",
    20: "FlipDone",
    21: "Shown",
    22: "SwapStart",
    23: "SwapWait",
    24: "Vsync",
    25: "Unfinished",
    26: "CopyWake",
    27: "ComposeDone",
    28: "FlipWork",
}

PID_DISP = 1
PID_GPU = 2
PID_THERMAL = 3
PID_KTRACE = 4
PID_SIGNPOST = 5
PID_JANK = 6

_KTRACE_RE = re.compile(
    r"^\s*(?P<ts>\d+(?:\.\d+)?)\s*(?P<unit>us|ms|s|ns)?\s+"
    r"(?:(?:0x[0-9a-fA-F]+)|(?P<tag>[\w.\-/:]+))\s*(?P<rest>.*)$"
)

_SIGNPOST_RE = re.compile(
    r"(?P<ts>\d+(?:\.\d+)?)\s*(?P<unit>us|ms|s|ns)?\s+"
    r"(?P<phase>begin|end|event|B|E|I)\s+"
    r"(?P<name>[^\s]+)(?:\s+(?P<rest>.*))?$",
    re.IGNORECASE,
)


def _to_us_from_unit(val: float, unit: str | None) -> float:
    u = (unit or "us").lower()
    if u == "s":
        return val * 1_000_000.0
    if u == "ms":
        return val * 1_000.0
    if u == "ns":
        return val / 1_000.0
    return val


def decode_ring(path: Path) -> tuple[int, int, int, list[tuple[int, int, int, int, int]]]:
    """Decode an ETR1 v1 FrameTrace ring file.

    Returns (numer, denom, wrapped, sorted_entries).
    """
    data = path.read_bytes()
    if len(data) < 48:
        raise ValueError(f"{path}: truncated FrameTrace header ({len(data)} bytes)")
    hdr = struct.unpack_from("<IIIIIIIIQQ", data, 0)
    magic, version, entry_bytes, capacity, _on, numer, denom, _rsv, next_idx, _now = hdr
    if magic != ERHAI_TRACE_MAGIC or version != ERHAI_TRACE_VERSION or entry_bytes != 24:
        raise ValueError(f"{path}: invalid FrameTrace header {hdr[:4]}")
    if capacity == 0 or next_idx == 0 or denom == 0:
        return numer, denom, 0, []
    wrapped = 1 if next_idx > capacity else 0
    count = min(next_idx, capacity)
    start = (next_idx % capacity) if wrapped else 0
    entries: list[tuple[int, int, int, int, int]] = []
    for i in range(count):
        off = 48 + ((start + i) % capacity) * 24
        if off + 24 > len(data):
            break
        e = struct.unpack_from("<QIIII", data, off)
        if e[1] != 0:
            entries.append(e)
    entries.sort(key=lambda e: e[0])
    return numer, denom, wrapped, entries


def parse_thermal_series(path: Path) -> list[dict[str, Any]]:
    """Parse thermal-series.txt key=value lines."""
    rows: list[dict[str, Any]] = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        rec: dict[str, Any] = {}
        for tok in line.split():
            if "=" not in tok:
                continue
            k, v = tok.split("=", 1)
            if v.lstrip("-").isdigit():
                rec[k] = int(v)
            else:
                rec[k] = v
        if "ms" in rec:
            rows.append(rec)
    rows.sort(key=lambda r: int(r["ms"]))
    return rows


def parse_ktrace_text(path: Path) -> list[dict[str, Any]]:
    """Parse ktrace/kdebug text lines into normalized event dicts (timestamp in us)."""
    events: list[dict[str, Any]] = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        m = _KTRACE_RE.match(s)
        if not m:
            continue
        ts_us = _to_us_from_unit(float(m.group("ts")), m.group("unit"))
        name = m.group("tag") or "kdebug"
        rest = (m.group("rest") or "").strip()
        low = (name + " " + rest).lower()
        is_preempt = any(
            kw in low for kw in ("preempt", "sched_switch", "wait_event", "stall", "wakeup_delay", "throttle")
        )
        events.append({
            "ts_us": ts_us,
            "name": name,
            "detail": rest,
            "preempt": is_preempt,
        })
    events.sort(key=lambda e: e["ts_us"])
    return events


def parse_signposts_text(path: Path) -> list[dict[str, Any]]:
    """Parse CoreAnimation / os_signpost text lines into normalized event dicts."""
    events: list[dict[str, Any]] = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        s = line.strip()
        if not s or s.startswith("#"):
            continue
        m = _SIGNPOST_RE.match(s)
        if not m:
            continue
        ts_us = _to_us_from_unit(float(m.group("ts")), m.group("unit"))
        ph_raw = m.group("phase").lower()
        if ph_raw in ("begin", "b"):
            ph = "B"
        elif ph_raw in ("end", "e"):
            ph = "E"
        else:
            ph = "i"
        events.append({
            "ts_us": ts_us,
            "ph": ph,
            "name": m.group("name"),
            "detail": (m.group("rest") or "").strip(),
        })
    events.sort(key=lambda e: e["ts_us"])
    return events


def _meta(name: str, pid: int, tid: int | None = None, args: dict[str, Any] | None = None) -> dict[str, Any]:
    ev: dict[str, Any] = {"name": name, "ph": "M", "pid": pid, "args": args or {}}
    if tid is not None:
        ev["tid"] = tid
    return ev


def _nearest_thermal(rows: list[dict[str, Any]], ms_keys: list[int], target_ms: float) -> dict[str, Any] | None:
    if not rows:
        return None
    idx = bisect.bisect_left(ms_keys, target_ms)
    if idx == 0:
        return rows[0]
    if idx >= len(rows):
        return rows[-1]
    before = rows[idx - 1]
    after = rows[idx]
    return before if abs(target_ms - before["ms"]) <= abs(after["ms"] - target_ms) else after


def classify_jank_frame(
    frame: dict[str, Any],
    *,
    period_ms: float,
    has_cap_nonzero: bool = False,
    thermal_sample: dict[str, Any] | None = None,
    has_ktrace_preempt: bool = False,
) -> tuple[str, list[str]]:
    """Classify a single long frame into one primary jank bucket with supporting reasons."""
    reasons: list[str] = []
    gpu_hw_ms = float(frame.get("gpu_hw_exec_ms", 0.0) or 0.0)
    gpu_render_ms = float(frame.get("gpu_render_ms", 0.0) or 0.0)
    dpu_work_us = float(frame.get("dpu_work_us", 0.0) or 0.0)
    flip_latch_ms = float(frame.get("flip_latch_ms", 0.0) or 0.0)
    fence_wait_ms = float(frame.get("fence_wait_ms", 0.0) or 0.0)
    swap_wait_ms = float(frame.get("swap_wait_ms", 0.0) or 0.0)
    copy_wake_ms = float(frame.get("copy_wake_ms", 0.0) or 0.0)
    submit_to_prog_ms = float(frame.get("submit_to_program_ms", 0.0) or 0.0)
    compose_ms = float(frame.get("compose_ms", 0.0) or 0.0)

    if has_cap_nonzero:
        reasons.append("gpu_cap_nonzero")
    if thermal_sample is not None:
        if int(thermal_sample.get("band", 0)) > 0:
            reasons.append(f"thermal_band={thermal_sample['band']}")
        if int(thermal_sample.get("gpuCap", 0)) > 0:
            reasons.append(f"thermal_gpuCap={thermal_sample['gpuCap']}")
    if reasons:
        return "thermal", reasons

    gpu_ms = max(gpu_hw_ms, gpu_render_ms)
    if gpu_ms >= 0.75 * period_ms:
        reasons.append(f"gpu_ms={gpu_ms:.3f}>={0.75 * period_ms:.3f}")
        return "gpu-bound", reasons

    if dpu_work_us >= 500.0 or (flip_latch_ms >= 1.5 * period_ms and gpu_ms < 0.5 * period_ms):
        if dpu_work_us >= 500.0:
            reasons.append(f"dpu_work_us={dpu_work_us:.1f}")
        if flip_latch_ms >= 1.5 * period_ms:
            reasons.append(f"flip_latch_ms={flip_latch_ms:.3f}")
        return "dpu-latch-bound", reasons

    if (fence_wait_ms >= 0.5 * period_ms or swap_wait_ms >= 1.5 * period_ms) and gpu_ms < 0.5 * period_ms:
        if fence_wait_ms >= 0.5 * period_ms:
            reasons.append(f"fence_wait_ms={fence_wait_ms:.3f}")
        if swap_wait_ms >= 1.5 * period_ms:
            reasons.append(f"swap_wait_ms={swap_wait_ms:.3f}")
        return "sync-wait", reasons

    if has_ktrace_preempt or copy_wake_ms >= 1.0 or submit_to_prog_ms >= 2.0:
        if has_ktrace_preempt:
            reasons.append("ktrace_preempt")
        if copy_wake_ms >= 1.0:
            reasons.append(f"copy_wake_ms={copy_wake_ms:.3f}")
        if submit_to_prog_ms >= 2.0:
            reasons.append(f"submit_to_program_ms={submit_to_prog_ms:.3f}")
        return "preemption", reasons

    if compose_ms >= 0.5 * period_ms or submit_to_prog_ms >= 0.5 * period_ms:
        if compose_ms >= 0.5 * period_ms:
            reasons.append(f"compose_ms={compose_ms:.3f}")
        if submit_to_prog_ms >= 0.5 * period_ms:
            reasons.append(f"submit_to_program_ms={submit_to_prog_ms:.3f}")
        return "cpu-bound", reasons

    return "unknown", ["no_dominant_signal"]


def convert_to_perfetto(
    *,
    gpu_ring: Path | None = None,
    disp_ring: Path | None = None,
    thermal_file: Path | None = None,
    ktrace_file: Path | None = None,
    signposts_file: Path | None = None,
    refresh_hz: float = 120.0,
    threshold_ms: float | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Build Perfetto Chrome Trace JSON and jank classification report."""
    if refresh_hz <= 0:
        raise ValueError("refresh_hz must be positive")
    period_ms = 1000.0 / refresh_hz
    long_thresh_ms = threshold_ms if threshold_ms is not None else (2000.0 / refresh_hz)

    trace_events: list[dict[str, Any]] = [
        _meta("process_name", PID_DISP, args={"name": "Display (NativeGopDisplay)"}),
        _meta("process_name", PID_GPU, args={"name": "GPU (PianoA830)"}),
        _meta("process_name", PID_THERMAL, args={"name": "Thermal"}),
        _meta("process_name", PID_KTRACE, args={"name": "ktrace/kdebug"}),
        _meta("process_name", PID_SIGNPOST, args={"name": "CoreAnimation Signposts"}),
        _meta("process_name", PID_JANK, args={"name": "Jank Classifier"}),
        _meta("thread_name", PID_DISP, 1, {"name": "Frames"}),
        _meta("thread_name", PID_DISP, 2, {"name": "Vsync"}),
        _meta("thread_name", PID_DISP, 3, {"name": "DisplayEvents"}),
        _meta("thread_name", PID_GPU, 1, {"name": "GPU Queue"}),
        _meta("thread_name", PID_GPU, 2, {"name": "GPU Freq/Cap"}),
        _meta("thread_name", PID_JANK, 1, {"name": "Long Frames"}),
    ]

    numer, denom = 1, 1
    gpu_entries: list[tuple[int, int, int, int, int]] = []
    disp_entries: list[tuple[int, int, int, int, int]] = []
    gpu_wrapped = 0
    disp_wrapped = 0

    if gpu_ring and gpu_ring.is_file():
        gn, gd, gpu_wrapped, gpu_entries = decode_ring(gpu_ring)
        numer, denom = gn, gd
    if disp_ring and disp_ring.is_file():
        dn, dd, disp_wrapped, disp_entries = decode_ring(disp_ring)
        if gpu_entries and (gn, gd) != (dn, dd):
            raise ValueError("timebase mismatch between cap.gpu.bin and cap.disp.bin")
        numer, denom = dn, dd

    # Normalize timestamps relative to earliest ring tick so Perfetto opens at t=0.
    all_t: list[int] = []
    if gpu_entries:
        all_t.append(gpu_entries[0][0])
    if disp_entries:
        all_t.append(disp_entries[0][0])
    t0 = min(all_t) if all_t else 0

    def to_us(t_ticks: int) -> float:
        return ((t_ticks - t0) * numer) / (denom * 1000.0)

    def dt_ms(dt_ticks: int) -> float:
        return (dt_ticks * numer) / (denom * 1_000_000.0)

    # Index GPU events for frame correlation and emit GPU trace slices/counters.
    gpu_sub_t: dict[int, int] = {}
    gpu_retire_t: dict[int, int] = {}
    gpu_hw_ms: dict[int, float] = {}
    cap_nonzero_ts_us: list[float] = []

    for t, kind, a, b, c in gpu_entries:
        ts_us = to_us(t)
        name = GPU_KINDS.get(kind, f"GpuKind{kind}")
        if kind == 1:  # GpuSubmit
            gpu_sub_t[a] = t
            trace_events.append({
                "name": name, "cat": "gpu", "ph": "i", "s": "t",
                "ts": ts_us, "pid": PID_GPU, "tid": 1,
                "args": {"fence": a, "pid": b, "queue": c},
            })
        elif kind == 2:  # GpuRetire
            ring = (c >> 8) & 0xFF
            polled = c & 1
            if a >= b and a - b < 10000:
                for fence in range(b + 1, a + 1):
                    gpu_retire_t.setdefault(fence, t)
            sub = gpu_sub_t.get(a)
            if sub is not None and t >= sub:
                trace_events.append({
                    "name": f"GPU Fence {a}", "cat": "gpu", "ph": "X",
                    "ts": to_us(sub), "dur": max(0.0, to_us(t) - to_us(sub)),
                    "pid": PID_GPU, "tid": 1,
                    "args": {"fence": a, "prev": b, "ring": ring, "polled": polled},
                })
            else:
                trace_events.append({
                    "name": name, "cat": "gpu", "ph": "i", "s": "t",
                    "ts": ts_us, "pid": PID_GPU, "tid": 1,
                    "args": {"fence": a, "prev": b, "ring": ring, "polled": polled},
                })
        elif kind == 3:  # GpuFreq
            trace_events.append({
                "name": "gpu_freq_mhz", "cat": "gpu", "ph": "C",
                "ts": ts_us, "pid": PID_GPU, "tid": 2,
                "args": {"mhz": a, "busy_permille": b},
            })
        elif kind == 10:  # GpuHwSpan
            gpu_hw_ms[a] = b / 1000.0
            trace_events.append({
                "name": f"HW Span {a}", "cat": "gpu", "ph": "X",
                "ts": max(0.0, ts_us - float(b)), "dur": float(b),
                "pid": PID_GPU, "tid": 1,
                "args": {"fence": a, "hw_us": b, "ring": c & 0xFF},
            })
        elif kind == 11:  # GpuCap
            tcap = a & 0xFF
            pcap = (a >> 8) & 0xFF
            ecap = (a >> 16) & 0xFF
            if tcap or pcap or ecap:
                cap_nonzero_ts_us.append(ts_us)
            trace_events.append({
                "name": "gpu_cap", "cat": "gpu", "ph": "C",
                "ts": ts_us, "pid": PID_GPU, "tid": 2,
                "args": {"tcap": tcap, "pcap": pcap, "ecap": ecap, "mhz": b},
            })
        else:
            trace_events.append({
                "name": name, "cat": "gpu", "ph": "i", "s": "t",
                "ts": ts_us, "pid": PID_GPU, "tid": 1,
                "args": {"a": a, "b": b, "c": c},
            })

    cap_nonzero_ts_us.sort()

    # Correlate Display events into per-frame records.
    swaps: dict[int, dict[str, int]] = {}
    contents: dict[int, dict[str, Any]] = {}
    frames: list[dict[str, Any]] = []
    last_shown_t: int | None = None

    for t, kind, a, b, c in disp_entries:
        ts_us = to_us(t)
        name = DISP_KINDS.get(kind, f"DispKind{kind}")
        if kind == 16:  # SwapSubmit
            swaps[a] = {"submit_t": t}
            trace_events.append({
                "name": name, "cat": "display", "ph": "i", "s": "t",
                "ts": ts_us, "pid": PID_DISP, "tid": 3, "args": {"swap_id": a},
            })
        elif kind == 17:  # SwapProgram
            rec: dict[str, Any] = {"content": c, "fence": b, "program_t": t, "swap_id": a}
            if a in swaps and "submit_t" in swaps[a]:
                rec["submit_t"] = swaps[a]["submit_t"]
            contents[c] = rec
            trace_events.append({
                "name": name, "cat": "display", "ph": "i", "s": "t",
                "ts": ts_us, "pid": PID_DISP, "tid": 3,
                "args": {"swap_id": a, "fence": b, "content": c},
            })
        elif kind == 18:  # FenceDone
            if a in contents:
                contents[a]["fence_done_t"] = t
                if b != 0 and (c & 5) == 5:
                    contents[a]["fence"] = b
        elif kind == 19:  # FlipRequest
            if a in contents:
                contents[a]["flip_req_t"] = t
        elif kind == 20:  # FlipDone
            if a in contents:
                contents[a]["flip_done_t"] = t
                if b & (1 << 16):
                    contents[a]["latch_us"] = c
        elif kind == 23:  # SwapWait
            if a in swaps and "submit_t" in swaps[a] and t >= swaps[a]["submit_t"]:
                swaps[a]["wait_ms"] = max(swaps[a].get("wait_ms", 0.0), dt_ms(t - swaps[a]["submit_t"]))
        elif kind == 24:  # Vsync
            trace_events.append({
                "name": "Vsync", "cat": "display", "ph": "i", "s": "t",
                "ts": ts_us, "pid": PID_DISP, "tid": 2,
                "args": {"seq": a, "delta_us": b},
            })
        elif kind == 26:  # CopyWake
            if a in contents:
                contents[a]["copy_wake_ms"] = b / 1000.0
        elif kind == 27:  # ComposeDone
            if a in contents:
                contents[a]["compose_ms"] = b / 1000.0
        elif kind == 28:  # FlipWork
            if a in contents:
                contents[a]["dpu_work_us"] = float(b)
        elif kind == 21:  # Shown
            rec = contents.get(a, {"content": a})
            frame_dur_ms = dt_ms(t - last_shown_t) if last_shown_t is not None and t >= last_shown_t else 0.0
            start_us = to_us(last_shown_t) if last_shown_t is not None else ts_us
            fence = rec.get("fence", 0)
            gpu_render = 0.0
            if fence and fence in gpu_sub_t and fence in gpu_retire_t and gpu_retire_t[fence] >= gpu_sub_t[fence]:
                gpu_render = dt_ms(gpu_retire_t[fence] - gpu_sub_t[fence])
            s2p = dt_ms(rec["program_t"] - rec["submit_t"]) if "program_t" in rec and "submit_t" in rec and rec["program_t"] >= rec["submit_t"] else 0.0
            fwait = dt_ms(rec["fence_done_t"] - rec["program_t"]) if "fence_done_t" in rec and "program_t" in rec and rec["fence_done_t"] >= rec["program_t"] else 0.0
            flip_latch = dt_ms(rec["flip_done_t"] - rec["flip_req_t"]) if "flip_done_t" in rec and "flip_req_t" in rec and rec["flip_done_t"] >= rec["flip_req_t"] else 0.0
            sw_id = rec.get("swap_id")
            swap_wait = float(swaps.get(sw_id, {}).get("wait_ms", 0.0)) if sw_id is not None else 0.0

            fobj: dict[str, Any] = {
                "content": a,
                "fence": fence,
                "flipped": bool(b),
                "start_us": start_us,
                "end_us": ts_us,
                "frame_ms": round(frame_dur_ms, 3),
                "gpu_hw_exec_ms": round(gpu_hw_ms.get(fence, 0.0), 3),
                "gpu_render_ms": round(gpu_render, 3),
                "submit_to_program_ms": round(s2p, 3),
                "fence_wait_ms": round(fwait, 3),
                "flip_latch_ms": round(flip_latch, 3),
                "dpu_work_us": round(float(rec.get("dpu_work_us", 0.0)), 1),
                "copy_wake_ms": round(float(rec.get("copy_wake_ms", 0.0)), 3),
                "compose_ms": round(float(rec.get("compose_ms", 0.0)), 3),
                "swap_wait_ms": round(swap_wait, 3),
            }
            if last_shown_t is not None:
                frames.append(fobj)
                trace_events.append({
                    "name": f"Frame {a}", "cat": "frame", "ph": "X",
                    "ts": start_us, "dur": max(0.0, ts_us - start_us),
                    "pid": PID_DISP, "tid": 1, "args": fobj,
                })
            last_shown_t = t

    # Parse optional external logs.
    thermal_rows = parse_thermal_series(thermal_file) if thermal_file and thermal_file.is_file() else []
    thermal_ms_keys = [int(r["ms"]) for r in thermal_rows]
    # Align thermal-series ms timestamps roughly to trace window midpoint if available.
    thermal_offset_ms = 0.0
    if thermal_rows and frames:
        trace_span_ms = (frames[-1]["end_us"] - frames[0]["start_us"]) / 1000.0
        therm_span_ms = thermal_rows[-1]["ms"] - thermal_rows[0]["ms"]
        thermal_offset_ms = thermal_rows[0]["ms"] + max(0.0, (therm_span_ms - trace_span_ms) / 2.0)

    for row in thermal_rows:
        ts_us = (float(row["ms"]) - thermal_offset_ms) * 1000.0
        trace_events.append({
            "name": "thermal_soc_c", "cat": "thermal", "ph": "C",
            "ts": ts_us, "pid": PID_THERMAL, "tid": 1,
            "args": {"soc_c": row.get("soc", 0) / 10.0, "band": row.get("band", 0), "gpuCap": row.get("gpuCap", 0)},
        })
        if "load_mW" in row:
            trace_events.append({
                "name": "thermal_load_mw", "cat": "thermal", "ph": "C",
                "ts": ts_us, "pid": PID_THERMAL, "tid": 2,
                "args": {"load_mW": row["load_mW"]},
            })

    ktrace_events = parse_ktrace_text(ktrace_file) if ktrace_file and ktrace_file.is_file() else []
    preempt_ts_us = [e["ts_us"] for e in ktrace_events if e["preempt"]]
    for e in ktrace_events:
        trace_events.append({
            "name": e["name"], "cat": "ktrace", "ph": "i", "s": "t",
            "ts": e["ts_us"], "pid": PID_KTRACE, "tid": 1,
            "args": {"detail": e["detail"], "preempt": e["preempt"]},
        })

    signpost_events = parse_signposts_text(signposts_file) if signposts_file and signposts_file.is_file() else []
    for e in signpost_events:
        ev: dict[str, Any] = {
            "name": e["name"], "cat": "signpost", "ph": e["ph"],
            "ts": e["ts_us"], "pid": PID_SIGNPOST, "tid": 1,
            "args": {"detail": e["detail"]},
        }
        if e["ph"] == "i":
            ev["s"] = "t"
        trace_events.append(ev)

    # Classify long frames.
    jank_counts: dict[str, int] = {}
    long_frames: list[dict[str, Any]] = []
    for f in frames:
        if f["frame_ms"] <= long_thresh_ms:
            continue
        s_us = f["start_us"]
        e_us = f["end_us"]
        cap_idx = bisect.bisect_left(cap_nonzero_ts_us, s_us)
        has_cap = cap_idx < len(cap_nonzero_ts_us) and cap_nonzero_ts_us[cap_idx] <= e_us
        p_idx = bisect.bisect_left(preempt_ts_us, s_us)
        has_preempt = p_idx < len(preempt_ts_us) and preempt_ts_us[p_idx] <= e_us
        mid_ms = ((s_us + e_us) / 2.0) / 1000.0 + thermal_offset_ms
        t_sample = _nearest_thermal(thermal_rows, thermal_ms_keys, mid_ms) if thermal_rows else None
        cls, reasons = classify_jank_frame(
            f,
            period_ms=period_ms,
            has_cap_nonzero=has_cap,
            thermal_sample=t_sample,
            has_ktrace_preempt=has_preempt,
        )
        jank_counts[cls] = jank_counts.get(cls, 0) + 1
        jf = {**f, "category": cls, "reasons": reasons}
        long_frames.append(jf)
        trace_events.append({
            "name": f"Jank:{cls}", "cat": "jank", "ph": "X",
            "ts": s_us, "dur": max(0.0, e_us - s_us),
            "pid": PID_JANK, "tid": 1,
            "args": {"category": cls, "reasons": reasons, "frame_ms": f["frame_ms"], "content": f["content"]},
        })

    trace_doc: dict[str, Any] = {
        "displayTimeUnit": "ms",
        "traceEvents": trace_events,
    }
    report: dict[str, Any] = {
        "refresh_hz": refresh_hz,
        "long_frame_threshold_ms": round(long_thresh_ms, 3),
        "gpu_events": len(gpu_entries),
        "gpu_wrapped": gpu_wrapped,
        "display_events": len(disp_entries),
        "display_wrapped": disp_wrapped,
        "thermal_samples": len(thermal_rows),
        "ktrace_events": len(ktrace_events),
        "signpost_events": len(signpost_events),
        "total_frames": len(frames),
        "long_frames": len(long_frames),
        "long_frame_pct": round(100.0 * len(long_frames) / len(frames), 3) if frames else 0.0,
        "jank_counts": dict(sorted(jank_counts.items())),
        "long_frame_details": long_frames,
    }
    return trace_doc, report


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--run-dir", type=Path, default=None, help="Bench directory containing cap.{disp,gpu}.bin and optional thermal-series.txt")
    ap.add_argument("--gpu-ring", type=Path, default=None)
    ap.add_argument("--disp-ring", type=Path, default=None)
    ap.add_argument("--thermal", type=Path, default=None)
    ap.add_argument("--ktrace", type=Path, default=None)
    ap.add_argument("--signposts", type=Path, default=None)
    ap.add_argument("--refresh-hz", type=float, default=120.0)
    ap.add_argument("--threshold-ms", type=float, default=None)
    ap.add_argument("--out", type=Path, required=True, help="Output Perfetto Chrome Trace JSON path")
    ap.add_argument("--report", type=Path, default=None, help="Optional JSON path for jank classification report")
    args = ap.parse_args()

    gpu_ring = args.gpu_ring or (args.run_dir / "cap.gpu.bin" if args.run_dir else None)
    disp_ring = args.disp_ring or (args.run_dir / "cap.disp.bin" if args.run_dir else None)
    thermal = args.thermal or (args.run_dir / "thermal-series.txt" if args.run_dir else None)

    trace_doc, report = convert_to_perfetto(
        gpu_ring=gpu_ring,
        disp_ring=disp_ring,
        thermal_file=thermal,
        ktrace_file=args.ktrace,
        signposts_file=args.signposts,
        refresh_hz=args.refresh_hz,
        threshold_ms=args.threshold_ms,
    )
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(trace_doc), encoding="utf-8")
    if args.report:
        args.report.parent.mkdir(parents=True, exist_ok=True)
        args.report.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(
        f"frames={report['total_frames']} long={report['long_frames']} ({report['long_frame_pct']}%) "
        f"jank_counts={report['jank_counts']} events={len(trace_doc['traceEvents'])} -> {args.out}"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
