#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline analysis of one passive muyu-trace drag capture. No device access."""
from __future__ import annotations

import argparse
import bisect
from collections import Counter, defaultdict
import json
import math
from pathlib import Path
import struct
import sys
from typing import NamedTuple

# ETR1 v1, drivers/soc/frametrace/FrameTrace.h
GPU_SUBMIT, GPU_RETIRE, GPU_HW = 1, 2, 10
SUBMIT, PROGRAM, FENCE, FLIP, FLIP_DONE, SHOWN = range(16, 22)
VSYNC, UNFINISHED, WAKE, COMPOSE, WORK, SWAP_KIND, PANEL, RETRY = range(24, 32)
IRQ, READ, END, MATRIX, TRACK, ROUTE, HID, RESULT = range(32, 40)
TRACK_BEGIN = 40
FULL, CURSOR = 2, 1
HEADER = struct.Struct("<8I2Q")
ENTRY = struct.Struct("<Q4I")


class Event(NamedTuple):
    t: int
    kind: int
    a: int
    b: int
    c: int


def read_ring(path: Path):
    data = path.read_bytes()
    if len(data) < HEADER.size:
        raise ValueError(f"{path.name} 缺少完整文件头")
    magic, version, size, cap, on, num, den, _, count, now = HEADER.unpack_from(data)
    if (magic, version, size) != (0x31525445, 1, ENTRY.size) or not num or not den or on:
        raise ValueError(f"{path.name} 格式、时钟或停采状态无效")
    if not cap or cap & (cap - 1) or len(data) != HEADER.size + cap * size:
        raise ValueError(f"{path.name} 容量或文件长度无效")
    events = []
    for i in range(max(0, count - cap), count):
        e = Event(*ENTRY.unpack_from(data, HEADER.size + (i % cap) * size))
        if not 0 < e.t <= now or not e.kind:
            raise ValueError(f"{path.name} 有未完成或时间无效的记录")
        events.append(e)
    events.sort(key=lambda e: e.t)
    return (num, den), events, max(0, count - cap), now


def dist(values):
    v = sorted(values)
    if not v:
        return {"n": 0, "p50": None, "p95": None, "p99": None, "max": None}
    return {"n": len(v), **{key: round(v[math.ceil(p * len(v)) - 1], 4)
                            for key, p in (("p50", .5), ("p95", .95), ("p99", .99), ("max", 1))}}


def stats(path):
    return dict(word.split("=", 1) for word in path.read_text().split() if "=" in word)


# Counts of events in the same time window. GPU jobs are deliberately not called frames.
STAGES = {
    "irq": "TLMM 触摸中断", "read": "SPI 读取尝试", "read_ok": "有效帧头",
    "matrix": "新 THP 矩阵", "tracked": "跟踪到单指", "raw": "滤波前位置变化",
    "filtered": "滤波后位置变化", "changed": "坐标变化 MOVE",
    "passed": "通过分频的 MOVE", "hid_call": "HID 调用", "hid_ok": "HID 成功 MOVE",
    "swap_all": "全部交换请求（含光标）", "submit": "桌面提交（已分类）",
    "program": "桌面编程", "wake": "显示线程取帧",
    "fence": "通过栅栏阶段", "flip": "请求翻页", "present": "桌面新画面完成",
    "latch": "硬件锁存（有时间戳）", "vsync": "VSync", "cursor": "纯光标编程",
    "gpu_submit": "GPU 提交（任务）", "gpu_retire": "GPU 完成通知",
}
LATENCIES = {
    "irq_worker": "中断 → 线程观察", "worker_read": "线程观察 → 开读",
    "spi": "SPI 整帧读取", "validate": "读取 → 校验通过", "extract": "矩阵解包及诊断",
    "track": "触点提取、跟踪和滤波",
    "route": "触点 → HID 路由", "pacer": "路由 → HID 调用", "hid": "HID 调用耗时",
    "worker_hid": "线程观察 → HID 返回", "irq_hid": "中断 → HID 返回",
    "submit_program": "桌面提交 → 编程", "program_wake": "编程 → 显示线程取帧",
    "wake_fence": "取帧 → 栅栏处理结束", "fence_flip": "栅栏结束 → 翻页请求",
    "flip_return": "翻页调用耗时", "flip_latch": "翻页请求 → 硬件锁存",
    "submit_latch": "桌面提交 → 硬件锁存", "gpu_job": "关联 GPU 任务提交 → 完成",
    "gpu_hw": "关联 GPU 硬件执行", "dpu_work": "DPU 编程工作",
    "compose": "显示驱动合成或复制", "submit_present": "桌面提交 → 驱动完成",
    "hid_submit_est": "HID 返回 → 桌面提交（估）", "worker_latch_est": "线程观察 → 锁存（估）",
    "irq_latch_est": "触摸中断 → 锁存（估）",
}
WINDOW = "窗口位置变化通知"
WINDOW_LATENCIES = {
    "hid_window_est": "HID 返回 → 窗口位置通知（估）",
    "window_submit_est": "窗口位置通知 → 桌面提交（估）",
    "window_latch_est": "窗口位置通知 → 硬件锁存（估）",
}
ASSOCIATION = "每组时间关联只取前两个刷新周期内最新的未用事件，无法证明窗口因该次触摸更新。"


class Analysis:
    def __init__(self, start, end, timebase, hz):
        self.start, self.end = start, end
        self.ms = timebase[0] / timebase[1] / 1e6
        self.seconds = (end - start) * self.ms / 1000
        self.hz = hz
        self.period = 1000 / hz
        self.times = {key: [] for key in STAGES}
        self.lat = {key: [] for key in LATENCIES}
        self.counts = Counter()
        self.moves = []  # tuples of (HID success, scanAbs, paired IRQ or 0)
        self.window_moves = []
        self.used_moves = set()
        self.move_details = {}
        self.irq_reads = self.timed_completions = self.gpu_matches = 0
        self.frames = []
        self.warnings = []

    def inside(self, t):
        return self.start <= t < self.end

    def mark(self, stage, t):
        if self.inside(t):
            self.times[stage].append(t)

    def span(self, key, t0, t1):
        if t0 and t1 and self.inside(t1):
            if t1 < t0:
                self.counts["inverted_" + key] += 1
            else:
                self.lat[key].append((t1 - t0) * self.ms)

    def touch(self, events):
        irqs, scans, pending = {}, {}, {}
        last_chip = None
        for t, kind, a, b, c in events:
            if kind == IRQ:
                self.mark("irq", t)
                irqs[a] = t
                continue
            scan = a | (b << 32)
            if not scan:  # out-of-band cancellation
                continue
            if scan > t:
                raise ValueError("触摸采样时间晚于记录时间")
            if kind == READ:
                irq = irqs.pop(c, 0) if c else 0
                if irq > scan:
                    irq = 0
                scans[scan] = {"irq": irq, "read": t}
                self.mark("read", t)
                if irq and self.inside(t):
                    self.irq_reads += 1
                self.span("irq_worker", irq, scan)
                self.span("worker_read", scan, t)
                continue
            s = scans.get(scan)
            if s is None:  # a report queued before capture
                continue
            if kind == END:
                self.span("spi", s["read"], t)
                s["end"] = t
                if c & (1 << 16):
                    self.mark("read_ok", t)
                    if self.inside(t):
                        if c & (1 << 17):
                            self.counts["aux_reads"] += 1
                        chip = c & 0xffff
                        if last_chip is not None:
                            step = (chip - last_chip) & 0xffff
                            if step != 1:
                                self.counts["chip_repeats" if not step else "chip_discontinuities"] += 1
                        last_chip = chip
                elif self.inside(t):
                    self.counts["read_errors" if c & (1 << 18) else "bad_headers"] += 1
            elif kind == MATRIX:
                self.mark("matrix", t)
                s["matrix"] = t
                self.span("validate", s.get("end"), t)
            elif kind == TRACK_BEGIN:
                self.span("extract", s.get("matrix"), t)
                s["extract"] = t
            elif kind == TRACK:
                self.span("track", s.get("extract"), t)
                s["track"] = t
                s["single"] = c != 0xffffffff and (c & 255) == 1 and not c & 1024
                if s["single"]:
                    self.mark("tracked", t)
                    if c & (1 << 11):
                        self.mark("raw", t)
                    if c & (1 << 12):
                        self.mark("filtered", t)
                if self.inside(t) and c != 0xffffffff:
                    for mask, key in ((256, "weak"), (512, "held"), (1024, "palm")):
                        if c & mask:
                            self.counts[key] += 1
                    if (c & 255) > 1:
                        self.counts["multi"] += 1
            elif kind == ROUTE:
                self.span("route", s.get("track"), t)
                if s.get("single") and not c & 256:
                    if self.inside(t) and c & 512:
                        self.counts["duplicate_moves"] += 1
                    if (c & 255) == 1:
                        self.mark("changed", t)
                        if c & 1024:
                            if self.inside(t):
                                self.counts["divided"] += 1
                        else:
                            self.mark("passed", t)
                            s["route"] = t
            elif kind == HID and c == 1 and "route" in s:
                pending[scan] = t
                self.mark("hid_call", t)
                self.span("pacer", s["route"], t)
            elif kind == RESULT and scan in pending:
                s["hid_begin"] = pending.pop(scan)
                self.span("hid", s["hid_begin"], t)
                if c:
                    if self.inside(t):
                        self.counts["hid_errors"] += 1
                    continue
                self.mark("hid_ok", t)
                self.span("worker_hid", scan, t)
                self.span("irq_hid", s["irq"], t)
                self.moves.append((t, scan, s["irq"]))
                self.move_details[scan] = {k: s[k] for k in
                    ("read", "end", "matrix", "extract", "track", "route", "hid_begin") if k in s}

    def window(self, path):
        rows = []
        for line in path.read_text().splitlines():
            tag, ticks = line.split()
            rows.append((tag, int(ticks)))
        # Early passive windows could call windowWillClose again during
        # termination. The first close ends observation, never extend coverage.
        if len(rows) >= 3 and rows[-2][0] == rows[-1][0] == "end" and rows[-2][1] <= rows[-1][1]:
            rows.pop()
            self.warnings.append("窗口关闭通知重复，使用首次关闭时间。")
        if (len(rows) < 2 or rows[0][0] != "begin" or rows[-1][0] != "end" or
                rows[0][1] > self.start or rows[-1][1] < self.end or
                any(t1 < t0 for (_, t0), (_, t1) in zip(rows, rows[1:]))):
            raise ValueError("窗口日志不完整，或与采集时间窗不匹配")
        self.times["window"] = []
        self.lat.update({key: [] for key in WINDOW_LATENCIES})
        previous = 0
        for tag, t in rows[1:-1]:
            if tag != "move":
                raise ValueError("未知窗口记录")
            self.window_moves.append(t)
            self.mark("window", t)
            i = bisect.bisect_right(self.moves, (t, math.inf)) - 1
            if i >= 0:
                hid = self.moves[i][0]
                if previous < hid and (t - hid) * self.ms <= 2 * self.period:
                    self.span("hid_window_est", hid, t)
            previous = t
        self.warnings.append("AppKit 可能合并或延后位置通知，通知数单列，不用于判定上屏帧率。")

    def display(self, events, gpu):
        # A GPU fence must be unique and have both endpoints. Never expand a
        # retire range across lanes, or equate all GPU jobs with desktop frames.
        submits, retires, spans = defaultdict(list), defaultdict(list), {}
        for t, kind, a, b, c in gpu:
            if kind == GPU_SUBMIT:
                self.mark("gpu_submit", t)
                submits[a].append(t)
            elif kind == GPU_RETIRE:
                self.mark("gpu_retire", t)
                retires[a].append(t)
            elif kind == GPU_HW:
                spans[a] = b / 1000

        swaps, programs, jobs = {}, {}, {}
        last_submit = 0
        latches = set()
        active = None
        for t, kind, a, b, c in events:
            if kind == VSYNC:
                self.mark("vsync", t)
            elif kind == SUBMIT:
                self.mark("swap_all", t)
                swaps[a] = t
            elif kind == PROGRAM:
                programs[(a, c)] = (t, swaps.pop(a, 0))
            elif kind == SWAP_KIND:
                prog, sub = programs.pop((a, b), (0, 0))
                if not prog:
                    continue
                if c == CURSOR:
                    self.mark("cursor", prog)
                if c != FULL:
                    continue
                j = jobs[b] = {"program": prog, "submit": sub}
                self.mark("program", prog)
                if sub:
                    self.mark("submit", sub)
                    self.span("submit_program", sub, prog)
                    # No ID crosses WindowServer. Only the latest successful MOVE
                    # since the previous full submit is eligible, at most once.
                    i = bisect.bisect_right(self.moves, (sub, math.inf)) - 1
                    if i >= 0:
                        hid, scan, irq = self.moves[i]
                        if last_submit < hid <= sub and (sub - hid) * self.ms <= 2 * self.period:
                            j.update(hid=hid, scan=scan, irq=irq or None, input_est=self.move_details[scan])
                            self.span("hid_submit_est", hid, sub)
                            if self.inside(hid):
                                self.used_moves.add(scan)
                    # AppKit notifications are independent observations. They
                    # may lag the compositor, so never require one to count a frame.
                    i = bisect.bisect_right(self.window_moves, sub) - 1
                    if i >= 0:
                        move = self.window_moves[i]
                        if last_submit < move and (sub - move) * self.ms <= 2 * self.period:
                            j["window_est"] = move
                            self.span("window_submit_est", move, sub)
                    last_submit = max(last_submit, sub)
            elif kind == WAKE:
                # One copy thread. A refresh or cursor job can reuse the same
                # content number. Never attach its flip to an unfinished base.
                active = a if (c & 0x1ff) == FULL else None
                if active is None:
                    continue
                self.mark("wake", t)
                j = jobs.setdefault(a, {})
                self.span("program_wake", j.get("program"), t)
                j["wake"] = t
            elif kind == FENCE and a == active and a in jobs and not c & 8:
                j = jobs[a]
                self.span("wake_fence", j.get("wake"), t)
                if c & 1:
                    self.mark("fence", t)
                    j["fence"] = t
                if c & 4 and b:
                    if self.inside(t):
                        self.counts["fenced_jobs"] += 1
                    if len(submits[b]) == len(retires[b]) == 1:
                        begin, finish = submits[b][0], retires[b][0]
                        if begin <= finish <= t:
                            j.update(gpu_submit=begin, gpu_retire=finish, gpu_fence=b)
                            self.span("gpu_job", begin, finish)
                            if self.inside(t):
                                self.gpu_matches += 1
                                if b in spans:
                                    self.lat["gpu_hw"].append(spans[b])
            elif kind == UNFINISHED and self.inside(t) and a == active and not c & 1:
                self.counts["unfinished"] += 1
            elif kind == FLIP and a == active and a in jobs:
                j = jobs[a]
                if not j.get("wake"):
                    continue
                self.mark("flip", t)
                self.span("fence_flip", j.get("fence"), t)
                j["flip"] = t
            elif kind == FLIP_DONE and a == active and a in jobs:
                self.span("flip_return", jobs[a].get("flip"), t)
            elif kind == WORK and a == active and a in jobs and self.inside(t):
                self.lat["dpu_work"].append(b / 1000)
            elif kind == COMPOSE and a == active and not c & 4 and self.inside(t):
                if c & 8:
                    self.counts["compose_aborted"] += 1
                else:
                    self.counts["composed"] += 1
                    self.lat["compose"].append(b / 1000)
            elif kind in (PANEL, RETRY):
                # A refresh with a new generation may be a retry of an unfinished
                # frame, or just a cursor generation. Require the original full job.
                if kind == RETRY:
                    if not jobs.get(a, {}).get("program"):
                        continue
                    if self.inside(t):
                        self.counts["presented_on_retry"] += 1
                j = jobs.pop(a, {})
                if kind == RETRY:
                    j["retry"] = True
                    j.pop("flip", None)
                self.mark("present", t)
                self.span("submit_present", j.get("submit"), t)
                latch = b | (c << 32)
                if not latch or latch > t or latch < j.get("flip", j.get("program", 0)):
                    if self.inside(t):
                        self.counts["missing_or_invalid_latch"] += 1
                    continue
                if latch in latches:
                    if self.inside(t):
                        self.counts["repeated_latch"] += 1
                    continue
                latches.add(latch)
                if self.inside(t):
                    self.timed_completions += 1
                self.mark("latch", latch)
                self.span("flip_latch", j.get("flip"), latch)
                self.span("submit_latch", j.get("submit"), latch)
                self.span("worker_latch_est", j.get("scan"), latch)
                self.span("irq_latch_est", j.get("irq"), latch)
                self.span("window_latch_est", j.get("window_est"), latch)
                if self.inside(latch):
                    self.frames.append({"content": a, "latch": latch, "present": t, **j})

    def summarize(self, before, after):
        stages = {}
        for name, samples in self.times.items():
            samples.sort()
            gaps = [(t - prev) * self.ms for prev, t in zip(samples, samples[1:])]
            stages[name] = {
                "n": len(samples), "rate": round(len(samples) / self.seconds, 3),
                "interval_ms": dist(gaps),
                "gaps_over_1_5T": sum(dt > 1.5 * self.period for dt in gaps),
                "gaps_over_2_5T": sum(dt > 2.5 * self.period for dt in gaps),
            }
        coverage = {}
        pairs = [
            ("irq_to_worker", self.irq_reads, len(self.times["read"])),
            ("gpu_fence", self.gpu_matches, self.counts["fenced_jobs"]),
            ("hardware_timestamp", self.timed_completions, len(self.times["present"])),
            ("hid_to_submit_est", len(self.lat["hid_submit_est"]), len(self.times["submit"])),
            ("hid_used_by_submit_est", len(self.used_moves), len(self.times["hid_ok"])),
            ("irq_to_latch_est", len(self.lat["irq_latch_est"]), len(self.times["latch"])),
        ]
        if "window" in self.times:
            pairs.extend([
                ("hid_to_window_est", len(self.lat["hid_window_est"]), len(self.times["window"])),
                ("window_to_submit_est", len(self.lat["window_submit_est"]), len(self.times["submit"])),
                ("window_to_latch_est", len(self.lat["window_latch_est"]), len(self.times["latch"])),
            ])
        for name, n, total in pairs:
            coverage[name] = {"matched": n, "total": total,
                              "pct": round(n * 100 / total, 2) if total else None}

        # Use actual VSync timestamps for missed opportunities, including two-period
        # gaps. Tolerance handles the different clock-read sites in the same ISR.
        vsync = self.times["vsync"]
        latches = self.times["latch"]
        missed = []
        if len(vsync) >= 2:
            for v in vsync:
                i = bisect.bisect_left(latches, v)
                neighbors = latches[max(0, i-1):i+1]
                if all(abs(x - v) * self.ms > self.period * .25 for x in neighbors):
                    missed.append(v)
        # Counts in contiguous windows keep short stalls visible without
        # extrapolating a potentially tiny trailing fraction to one second.
        buckets = []
        parts = max(1, round(self.seconds))
        for i in range(parts):
            lo = self.start + (self.end - self.start) * i // parts
            hi = self.start + (self.end - self.start) * (i + 1) // parts
            row = {name: bisect.bisect_left(ts, hi) - bisect.bisect_left(ts, lo)
                   for name, ts in self.times.items()}
            buckets.append({"start_ms": round((lo - self.start) * self.ms, 2),
                            "duration_ms": round((hi - lo) * self.ms, 2), "counts": row})

        rates = {k: v["rate"] for k, v in stages.items()}
        if not self.irq_reads:
            self.warnings.append("没有配对的 TLMM 中断，输入延迟从工作线程观察到数据开始。")
        elif self.irq_reads < len(self.times["read"]):
            self.warnings.append("仅部分读取能配对 TLMM 中断，IRQ 延迟仅覆盖配对样本。")
        if self.counts["missing_or_invalid_latch"] or self.counts["repeated_latch"]:
            self.warnings.append("部分完成事件缺少独立、可信的硬件时间戳，锁存计数为下限。")
        if not self.lat["gpu_job"]:
            self.warnings.append("没有可唯一匹配的 GPU 完成序号，栅栏阶段仍可单独观察。")
        if not self.lat["gpu_hw"]:
            self.warnings.append("缺少 GPU 硬件执行时间，不能将栅栏等待全部归给 GPU。")
        if rates["vsync"] < self.hz * .9 or rates["vsync"] > self.hz * 1.1:
            self.warnings.append("实测 VSync 与目标偏差超过 10%，请核对刷新模式及中断覆盖。")
        if self.counts["multi"] or self.counts["palm"]:
            self.warnings.append("捕获了多指或掌触，单指拖动结果可能受影响。")
        if rates["tracked"] < .9 * rates["matrix"]:
            self.warnings.append("超过 10% 的矩阵没有单指触点，请核对接触连续性和跟踪。")
        if rates["submit"] < .9 * rates["program"]:
            self.warnings.append("部分桌面编程找不到提交编号，提交速率为下限。")
        if len(self.lat["hid_submit_est"]) < .7 * len(self.times["submit"]):
            self.warnings.append("HID 与桌面提交时间配对不足 70%，估计延迟只覆盖部分样本。")
        for key in ("mode", "active_div", "min_interval_us", "deadband", "use_hw_ts"):
            if before.get(key) != after.get(key):
                self.warnings.append(f"采集前后 {key} 发生变化。")

        diagnosis = self.diagnose(rates)
        return {
            "window": {"start_abs": self.start, "end_abs": self.end, "seconds": round(self.seconds, 6),
                       "tick_ms": self.ms, "target_hz": self.hz},
            "diagnosis": diagnosis, "warnings": self.warnings, "association_note": ASSOCIATION,
            "stages": stages, "latency_ms": {k: dist(v) for k, v in self.lat.items()},
            "coverage": coverage, "counters": dict(self.counts),
            "vsync_without_known_full_latch": len(missed) if len(vsync) >= 2 else None,
            "touch_stats_outer_window": {"before": before, "after": after},
            "buckets": buckets, "frames_abs": self.frames,
        }

    def diagnose(self, r):
        # Find the first large loss relative to the requested display cadence.
        # 240 -> 120 Hz is normal on a 120 Hz panel. Rate alone never proves cost.
        if ("window" in r and not r["window"]) or r["tracked"] < 10 or r["changed"] < 5 or not r["program"]:
            return "证据不足，缺少持续单指移动或新版桌面编程事件。"
        if r["vsync"] and r["vsync"] < .9 * self.hz:
            return "先核对面板 VSync 频率及中断覆盖，当前无法按目标刷新率归因。"
        if self.counts["multi"] > .05 * len(self.times["matrix"]):
            return "多指样本过多，无法按单指拖窗归因。"
        if r["tracked"] < .8 * r["matrix"]:
            return "单指跟踪覆盖不足 80%，先检查手指是否持续接触、弱触和跟踪中断。"
        if r["present"] >= .9 * self.hz:
            if r["latch"] < .9 * self.hz:
                return "桌面完成速率接近目标，独立硬件时间戳不足，无法确认上屏帧率。"
            if "window" in r and r["window"] < .9 * self.hz:
                return "桌面锁存接近目标，但窗口通知偏少。检查通知合并及其他桌面动画，无法单凭通知判定掉帧。"
            return "桌面完成速率接近目标，检查锁存间隔、长尾延迟和移动是否均匀。"
        stages = (
            ("read", "整帧读取尝试不足，检查中断配对、轮询和读取间隔"),
            ("read_ok", "有效帧头不足，检查传输错误与坏帧头"),
            ("matrix", "有效矩阵不足，检查触摸中断、SPI 读取和帧头计数"),
            ("tracked", "单指跟踪减少，检查手指是否持续接触、弱触和掌触"),
            ("raw", "滤波前变化不足，检查手指速度、触点提取和保持帧"),
            ("filtered", "对比滤波前后的变化率，检查手指停顿、跟踪保持和滤波"),
            ("changed", "路由输出减少，检查坐标去重和 deadband"),
            ("passed", "移动分频处减少，检查 active_div"),
            ("hid_call", "路由后调用减少，检查合并、排队及延后发送"),
            ("hid_ok", "HID 成功返回减少，检查上报错误"),
            ("submit", "HID 至已分类桌面提交之间减少，检查系统手势、窗口合成与提交排队"),
            ("program", "HID 至桌面编程之间减少，检查系统手势、窗口合成与提交排队"),
            ("wake", "桌面编程后取帧减少，检查等待槽合并及显示线程排队"),
            ("fence", "通过栅栏的任务减少，检查 GPU 完成和未完成事件"),
            ("present", "栅栏后桌面完成减少，检查翻页、复制回退和 DPU 锁存"),
        )
        for name, reason in stages:
            if name == "submit" and r["submit"] < .9 * r["program"]:
                continue  # Unmatched IDs are a coverage issue.
            if r[name] < .9 * self.hz:
                return f"首个低于目标 90% 的环节为{STAGES[name]}（{r[name]:.1f}/s）。{reason}。"
        return "未定位到持续速率下降。"


def analyze(directory: Path, hz=120.0, window_log=None):
    if not math.isfinite(hz) or hz <= 0:
        raise ValueError("刷新率必须为有限正数")
    window = json.loads((directory / "cap.window.json").read_text())
    if not isinstance(window, dict) or not all(type(window.get(k)) is int for k in ("start", "end")):
        raise ValueError("缺少采集起止时间")
    start, end = window["start"], window["end"]
    rings, wrapped = {}, {}
    clock = None
    for name in ("touch", "disp", "gpu"):
        timebase, events, lost, now = read_ring(directory / f"cap.{name}.bin")
        if clock and clock != timebase:
            raise ValueError("采集时钟不一致")
        if not 0 < start < end <= now:
            raise ValueError("采集时间窗无效或晚于快照")
        if lost and events[0].t > start:
            raise ValueError(f"{name} 环已回绕并覆盖测量时间窗，请缩短采集时长")
        if events and not any(start <= e.t < end for e in events):
            raise ValueError(f"{name} 环与测量时间窗没有重叠")
        clock, rings[name], wrapped[name] = timebase, events, lost
    if not any(e.kind == READ for e in rings["touch"]):
        raise ValueError("没有触摸读取记录")
    if not any(e.kind == SWAP_KIND for e in rings["disp"]):
        raise ValueError("未找到桌面分类事件，请确认显示驱动版本及窗口活动")
    analysis = Analysis(start, end, clock, hz)
    if not .5 <= analysis.seconds <= 60:
        raise ValueError("采集时长超出拖窗测量范围")
    analysis.touch(rings["touch"])
    if window_log is not None:
        analysis.window(window_log)
    analysis.display(rings["disp"], rings["gpu"])
    report = analysis.summarize(stats(directory / "touch.before.txt"), stats(directory / "touch.after.txt"))
    report["overwritten_before_window"] = wrapped
    return report


def print_report(report):
    win = report["window"]
    print(f"单指拖窗  {win['seconds']:.3f} s  目标 {win['target_hz']:g} Hz")
    print(report["diagnosis"])
    key_stages = ("matrix", "hid_ok", "window", "submit", "present", "latch", "vsync")
    print("  ".join(f"{STAGES.get(k, WINDOW)} {report['stages'][k]['rate']:.1f}/s"
                    for k in key_stages if k in report["stages"]))
    print("各环节每秒速率、间隔 P95（ms）、超过 1.5 个刷新周期的间隔数")
    for k, s in report["stages"].items():
        name = STAGES.get(k, WINDOW)
        print(f"  {s['rate']:7.2f}/s  {fmt(s['interval_ms']['p95'])}  {s['gaps_over_1_5T']:4d}  {name}")
    print("耗时（ms）  P50      P95      P99      最大值   样本数")
    for k, d in report["latency_ms"].items():
        name = LATENCIES[k] if k in LATENCIES else WINDOW_LATENCIES[k]
        print("  " + " ".join(fmt(d[x]) for x in ("p50", "p95", "p99", "max")) + f"  {d['n']:5d}  {name}")
    print(report["association_note"])
    for name, row in report["coverage"].items():
        print(f"  {name}  {row['matched']}/{row['total']}  {fmt(row['pct'])}%")
    print("事件计数", report["counters"])
    print("未匹配到桌面硬件锁存的 VSync 数", report["vsync_without_known_full_latch"])
    for msg in report["warnings"]:
        print("注意", msg)


def fmt(v):
    return "       —" if v is None else f"{v:8.3f}"


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("directory", type=Path)
    p.add_argument("--hz", type=float, default=120.0)
    p.add_argument("--window-log", type=Path, help="optional stdout from auto-window-drag --finger")
    p.add_argument("--json", action="store_true", help="emit the complete report with raw per-frame ticks")
    args = p.parse_args()
    try:
        report = analyze(args.directory, args.hz, args.window_log)
    except (ValueError, OSError) as exc:
        print(f"finger_drag: {exc}", file=sys.stderr)
        return 1
    if args.json:
        print(json.dumps(report, ensure_ascii=False, indent=2, allow_nan=False))
    else:
        print_report(report)
    return 0


if __name__ == "__main__":
    sys.exit(main())
