#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare two sleep-snapshot.sh reports from one interactive wake test."""
import argparse
import json
from pathlib import Path
import re
import struct


CPU_STATES = ("wfi", "pc", "rail-pc", "l3-off", "cx-ret", "llcc-off")
DOMAINS = ("aosd", "cxsd", "ddr")
FLUSH_PATTERN = r', flush (\d+) \(s:(\d+) w:(\d+) busy:(\d+) err:(\d+)\)'


def field(data, pattern):
    matches = re.findall(pattern, data, re.M)
    if len(matches) != 1:
        raise ValueError(f"expected one match for {pattern}, got {len(matches)}")
    return matches[0]


def standby_gauge(folder, sleep_ms):
    """Pair the last complete BATTMGR sample before sleep with a fresh resume cycle."""
    target = int((folder / "standby-seconds").read_text())
    if not 60 <= target <= 86400 or not target * 1000 - 5000 <= sleep_ms <= target * 1000 + 5000:
        raise ValueError("standby did not cover the requested timer window")

    def read(which):
        data = (folder / f"power.{which}").read_text()
        if field(data, r'^\s*"TelemetryValid" = (\S+)$') != "Yes":
            raise ValueError(f"invalid telemetry in {which}")
        gauge = field(data, r'^\s*"MuyuStandbyGauge" = \{([^{}]+)\}$')
        values = {}
        for item in gauge.split(","):
            match = re.fullmatch(r'\s*"(\w+)"\s*=\s*(\d+)\s*', item)
            if not match or match[1] in values:
                raise ValueError(f"ambiguous standby gauge in {which}")
            values[match[1]] = int(match[2])
        needed = {"Sequence"} | {p + k for p in ("Now", "Entry", "Resume")
                                 for k in ("Ms", "Cycle", "Battery", "Uah", "Uv", "Port")}
        if not needed <= values.keys():
            raise ValueError(f"incomplete standby gauge in {which}")
        epoch = int(field(data, r'^epoch=(\d+)$'))
        if not -1000 <= epoch * 1000 - values["NowMs"] <= 7000:
            raise ValueError(f"stale battery sample in {which}")
        if values["NowPort"] != 1:
            raise ValueError(f"USB port is connected or unknown in {which}")
        if (values["NowBattery"] != 1 or not 0 < values["NowUah"] <= 25000000 or
                not 2500000 <= values["NowUv"] <= 4800000 or
                values["NowUah"] // 1000 != int(field(data, r'^\s*"AppleRawCurrentCapacity" = (\d+)$')) or
                values["NowUv"] // 1000 != int(field(data, r'^\s*"Voltage" = (\d+)$'))):
            raise ValueError(f"inconsistent battery counter in {which}")
        return values

    before, after = read("before"), read("after")
    if (after["Sequence"] != before["Sequence"] + 1 or
            not before["NowCycle"] <= after["EntryCycle"] < after["ResumeCycle"] <= after["NowCycle"] or
            after["ResumeCycle"] != after["EntryCycle"] + 2 or
            not before["NowMs"] <= after["EntryMs"] < after["ResumeMs"] <= after["NowMs"]):
        raise ValueError("missing or unrelated standby gauge pair")
    for p, endpoint in (("Entry", before), ("Resume", after)):
        if (after[p + "Port"] != 1 or after[p + "Battery"] != 1 or not 0 < after[p + "Uah"] <= 25000000 or
                not 2500000 <= after[p + "Uv"] <= 4800000):
            raise ValueError(f"invalid battery-only {p} sample")
        if after[p + "Cycle"] == endpoint["NowCycle"] and any(
                after[p + k] != endpoint["Now" + k] for k in ("Ms", "Uah", "Uv")):
            raise ValueError(f"two readings for the same {p} cycle")
    elapsed = after["ResumeMs"] - after["EntryMs"]
    if elapsed < sleep_ms or elapsed > sleep_ms + 30000:
        raise ValueError("gauge samples do not closely bracket suspend")
    uah = after["EntryUah"] - after["ResumeUah"]
    if uah <= 0:
        raise ValueError("standby gauge did not register a discharge")
    mean_uv = (after["EntryUv"] + after["ResumeUv"]) / 2
    mwh = uah * mean_uv / 1e9
    return dict(milliseconds=elapsed, uah=uah, mean_uv=mean_uv, mwh=mwh,
                ma=uah * 3600 / elapsed, mw=mwh * 3600000 / elapsed)


def power_window(folder, mode, sleep_ms):
    """Endpoint measurements include awake overhead. Never use sleep_ms as the energy denominator."""
    if (folder / "status").read_text().strip() != "done" or (folder / "failed").exists():
        raise ValueError("power window did not finish")
    samples = []
    for suffix in ("before", "wake", "after"):
        data = (folder / f"power.{suffix}").read_text()
        def prop(name):
            return field(data, rf'^\s*"{name}" = (\S+)$')
        online = mode == "connected"
        expected = "Yes" if online else "No"
        if any(prop(name) != expected for name in ("ExternalConnected", "AppleRawExternalConnected")):
            raise ValueError(f"external power mismatch in {suffix}")
        source = "AC Power" if online else "Battery Power"
        if f"drawing from '{source}'" not in data or (not online and prop("IsCharging") != "No"):
            raise ValueError(f"inconsistent power source in {suffix}")
        epoch = int(field(data, r"^epoch=(\d+)$"))
        updated = int(prop("UpdateTime"))
        samples.append((epoch, updated, int(prop("AppleRawCurrentCapacity")), int(prop("Voltage"))))
    start, wake, end = samples
    if not start[0] < wake[0] <= end[0] or sleep_ms > (wake[0] - start[0] + 1) * 1000:
        raise ValueError("suspend outside power sample interval")
    result = f"{mode} endpoints; {end[0]-start[0]} s including awake time"
    if (folder / "standby-seconds").exists():
        if online:
            raise ValueError("standby measurement requires unplugged battery power")
        if (folder / "usb").exists():
            receipt = (folder / "usb").read_text()
            if (int(field(receipt, r'^detached=(\d+)$')) > start[0] or
                    int(field(receipt, r'^verified=(\d+)$')) < end[0]):
                raise ValueError("USB link checks do not cover the battery samples")
        gauge = standby_gauge(folder, sleep_ms)
        return (result + f"; {gauge['uah']} uAh over {gauge['milliseconds']/1000:.3f} s, "
                f"mean endpoint voltage {gauge['mean_uv']/1e6:.4f} V, approx {gauge['mwh']:.2f} mWh, "
                f"gauge-window mean {gauge['ma']:.2f} mA / {gauge['mw']:.1f} mW "
                f"(includes {(gauge['milliseconds']-sleep_ms)/1000:.3f} s outside kernel suspend)")
    if online:
        return result + "; external power, battery drain not estimated"
    elapsed = end[1] - start[1]
    if (elapsed <= 0 or any(abs(t[0]-t[1]) > 5 for t in (start, end))
            or any(not 2500 <= t[3] <= 4800 or not 0 <= t[2] <= 25000 for t in (start, end))):
        return result + "; stale or invalid gauge, energy unavailable"
    mah = start[2] - end[2]
    if mah <= 0:
        return result + "; no measurable discharge"
    v = (start[3] + end[3]) / 2000
    return (result + f"; gauge delta {mah} mAh in {elapsed} s, "
            f"approx {v * mah:.1f} mWh, whole-window mean {3600 * mah / elapsed:.0f} mA")


def apss_delta(before, after):
    """APSS is the application processor subsystem, reported separately by SMEM."""
    def sample(data):
        m = re.search(r'; smem apss (\d+)/(\d+)\.(\d{3})s(\*?)', data)
        if not m or m[4]:
            return None
        return int(m[1]), int(m[2]) * 1000 + int(m[3])

    old, new = sample(before), sample(after)
    if old is None or new is None:
        return "APSS unavailable"
    count, ms = new[0] - old[0], new[1] - old[1]
    if count < 0 or ms < 0:
        raise ValueError("APSS counter decreased")
    return f"APSS +{count}/{ms} ms"


def check_rtc_timer(before, after):
    """Distinguish RTC feeds from a terminal alarm or the kernel time limit."""
    pattern = (r'irqs hall:(\d+) pon:(\d+) rtc:(\d+) foreign:(\d+), '
               r'rtc_feeds:(\d+) rtc_fail:(\d+), pon_arm:[01] rtc_arm:([01])')
    old, new = (tuple(map(int, field(text, pattern))) for text in (before, after))
    hall, key, rtc, foreign, feeds, failures = (b - a for a, b in zip(old[:6], new[:6]))
    if (not new[6] or hall or key or foreign or failures or feeds < 0 or
            int(field(after, r'\btimer (\d+)\b')) != int(field(before, r'\btimer (\d+)\b')) + 1):
        raise ValueError("RTC maintenance and final timer wake do not match")
    if rtc == feeds + 1:
        return f"RTC interrupts +{rtc}: {feeds} maintenance, 1 final RTC alarm"
    # piano_s2idle_loop can reach CNTVCT's deadline before the RTC interrupt
    # arrives. Only allow that case at the unchanged, explicitly armed limit.
    if rtc == feeds and feeds > 0:
        pattern = r'^machdep\.piano_sleep: .* max (\d+) s;'
        limit = int(field(after, pattern))
        elapsed = int(field(after, r'last (\d+) ms by timer,'))
        if (limit > 0 and int(field(before, pattern)) == limit and
                0 <= elapsed - 1000 * limit < 1000):
            return f"RTC interrupts +{rtc}: {feeds} maintenance, kernel timer reached {limit} s"
    raise ValueError("unmatched RTC interrupts or missing timer deadline")


def rpmh_delta(before, after, required=()):
    """RPMh counters cover the snapshot interval, including awake time."""
    def sample(data):
        match = re.search(r'; rpmh (aosd [^;]+?) \[@([^\]]+)\]', data)
        if not match:
            return {}
        offsets = match[2].split("/")
        if len(offsets) != len(DOMAINS):
            raise ValueError("invalid RPMh offset list")
        values = {}
        for name, offset in zip(DOMAINS, offsets):
            # XNU also prints zero entries for a missing record.
            if offset == "-":
                continue
            count, sec, ms = field(match[1], rf'\b{name} (\d+) entries (\d+)\.(\d{{3}}) s')
            values[name] = (int(offset, 16), int(count), int(sec) * 1000 + int(ms))
        return values

    old, new = sample(before), sample(after)
    summary = []
    for name in DOMAINS:
        if name not in old or name not in new:
            if name in required:
                raise ValueError(f"{name} counter unavailable")
            summary.append(f"{name} unavailable")
            continue
        addr, count, ms = new[name]
        prev, n0, ms0 = old[name]
        if addr != prev or count < n0 or ms < ms0:
            raise ValueError(f"{name} counter moved or decreased")
        if name in required and (count == n0 or ms == ms0):
            raise ValueError(f"no new {name} residency confirmed")
        summary.append(f"{name} +{count-n0}/{ms-ms0} ms")
    return ", ".join(summary)


def mmcx_status(after, required=False):
    if "; mmcx_last(" not in after and not required:
        return ""
    n, display, video, allowed, slot = field(
        after, r'; mmcx_last\(n=(\d+),d=([01]),v=([01]),allow=([01]),sleep=([a-z]+)\)')
    if n != field(after, r'suspends (\d+)'):
        raise ValueError("MMCX sample belongs to a different suspend")
    request = field(after, r'mmcx_rel=([01])\(')
    if (allowed == "1") != (request == display == video == "1"):
        raise ValueError("MMCX gate disagrees with suspend inputs")
    if required and (allowed != "1" or slot != "zero"):
        raise ValueError(f"MMCX release not confirmed: d={display} v={video} allow={allowed} sleep={slot}")
    return f", MMCX d={display} v={video} allow={allowed} sleep={slot}"


def boundary_summary(lines, slots, required, after=None):
    """Pair raw island counters just outside the idle loop, separately from host snapshots."""
    clock = [line for line in lines if line.startswith("boundary hz=")]
    edge_lines = [line for line in lines if line.startswith("edge ")]
    if not clock and not edge_lines and not any(row.startswith("boundary ") for row in lines):
        return []
    if len(clock) != 1 or len(edge_lines) != 4:
        raise ValueError("incomplete sleep boundary report")
    timing = re.fullmatch(r'boundary hz=(\d+) entry=(\d+),(\d+) wake=(\d+),(\d+)', clock[0])
    if not timing:
        raise ValueError("malformed counter boundary")
    hz, pre_start, pre_end, post_start, post_end = map(int, timing.groups())
    if not hz or not (0 < pre_start <= pre_end < post_start <= post_end):
        raise ValueError("nonmonotonic counter boundary")
    upper = post_end - pre_start
    # The idle loop is inside both edge captures. The lower bound is for
    # the time between the two reads of a record, not for CPU residency.
    output = [f"Boundary samples span {(post_start-pre_end)*1000/hz:.3f} to {upper*1000/hz:.3f} ms"]
    offsets = {}
    if after:
        ms = re.search(r'last (\d+) ms by ', after)
        if ms and int(ms[1]) * hz > upper * 1000:
            raise ValueError("reported suspend exceeds the capture interval")
        positions = re.search(r'; rpmh aosd [^;]+?\[@([^\]]+)\]', after)
        if positions:
            offsets = dict(zip(DOMAINS, positions[1].split("/")))
    for name in (*DOMAINS, "apss", "adsp", "adsp_island"):
        rows = [line for line in lines if line.startswith(f"boundary {name} ")]
        if len(rows) != 1:
            raise ValueError(f"missing or duplicate {name} boundary")
        if rows[0].endswith(" unavailable") or hz != 19200000:
            if name in required:
                raise ValueError(f"unverified boundary clock or unavailable {name}")
            output.append(f"{name} boundary unavailable")
            continue
        m = re.fullmatch(r'boundary \w+ off=(\w+) entry=(\d+),(\d+),(\d+),(\d+) wake=(\d+),(\d+),(\d+),(\d+)', rows[0])
        if not m:
            raise ValueError(f"malformed {name} boundary")
        if name in offsets and (offsets[name] == "-" or int(offsets[name], 16) != int(m[1], 0)):
            raise ValueError(f"{name} boundary offset differs from sysctl")
        n0, e0, x0, a0, n1, e1, x1, a1 = map(int, m.groups()[1:])
        if n1 < n0 or e1 < e0 or x1 < x0 or a1 < a0:
            raise ValueError(f"{name} boundary counter decreased")
        if max(e0, x0) > pre_end or max(e1, x1) > post_end:
            raise ValueError(f"{name} future timestamp")
        # Accumulated ticks exclude the current open period. Include only the part
        # after the entry sample and identify carried-in intervals explicitly.
        d = (a1 + (post_end - e1 if e1 > x1 else 0)) - (a0 + (pre_end - e0 if e0 > x0 else 0))
        if not 0 <= d <= upper:
            raise ValueError(f"{name} residency outside measurement window")
        if name in required and (n1 <= n0 or d == 0 or e1 < pre_start or e1 == e0):
            raise ValueError(f"no fresh {name} entry at CPU park")
        flags = (" carried-in" if e0 > x0 else "") + (" open-at-wake" if e1 > x1 else "")
        output.append(f"{name} at park +{n1-n0}/{d*1000/hz:.3f} ms{flags}")
    banks = set()
    for row in edge_lines:
        m = re.fullmatch(r'edge tcs([3-6]) en=(\w+)/(\w+) comparable=(\w+) issued=(\w+) fresh=(\w+) retained=(\w+) unknown=(\w+)', row)
        if not m:
            raise ValueError("invalid command edge report")
        bank, start, end, paired, issued, fresh, old, unknown = (int(v, 0) for v in m.groups())
        expected = sum(1 << j for group in slots.values() for t, j in group if t == bank)
        if (bank in banks or start != expected or end > 0xffff or paired & ~(start & end)
                or (issued | fresh | old) & ~paired or fresh & old or unknown != (start | end) & ~fresh):
            raise ValueError(f"TCS{bank} inconsistent masks")
        banks.add(bank)
        output.append(f"TCS{bank} completion edges {fresh.bit_count()}/{start.bit_count()}, "
                      f"retained {old.bit_count()}, unknown {unknown.bit_count()} (includes retained)")
    return output


def check_adsp(before, after, report):
    """An acknowledged handover is separate from residency and vote completion."""
    pattern = (r'"muyu-adsp-rails" = "gen=(\d+) signal=1 accepted=1 clear=0 '
               r'release-owed=0 failures=0 rc=0"')
    if field(before, pattern) != field(after, pattern):
        raise ValueError("ADSP generation changed")
    if field(report, r"^adsp-at-park accepted=(\d+)$") != "1":
        raise ValueError("ADSP handover not accepted at park")
    cache = "\n".join(row for row in report.splitlines() if " cache (" in row)
    for rail in ("lcx", "lmx"):
        active, sleep = field(cache, rf'\b{rail}\.lvl\(0x[0-9a-f]+\)=(0x[0-9a-f]+)/(0x[0-9a-f]+)')
        if int(active, 16) or int(sleep, 16):
            raise ValueError(f"nonzero cached ADSP {rail} request")
    return "ADSP handover accepted, no outstanding boot votes; cached LCX and LMX zero"


def dsp_power_samples(report):
    """Read complete, bounded DSPPM / SysMon pairs. Events may predate CPU park."""
    count, clients, event, feature = (int(v, 0) for v in field(
        report, r"^dsp-power rows=(\w+) clients=(\w+) event=(\w+) feature=(\w+)$"))
    feature_len = (feature >> 16) & 0xfff
    if (not 2 <= count <= 16 or not 0 < clients <= 0x200000 - 52 or clients & 3 or
            not 4 <= event <= 0x200000 - 32 or event & 3 or feature >> 28 != 2 or
            feature_len < 36 or feature_len & 3 or event - 4 + feature_len > 0x200000):
        raise ValueError("missing ADSP power items or invalid SysMon feature")
    lo, hi = map(int, field(report, r"^boundary hz=19200000 entry=\d+,(\d+) wake=(\d+),\d+$"))
    data = [line for line in report.splitlines() if line.startswith(("dsppm ", "q6-event "))]
    if len(data) != 2 * count:
        raise ValueError("incomplete ADSP resources")
    rows = []
    for i in range(count):
        pm = re.fullmatch(rf"dsppm {i} t=(\d+) ver=(\d+) lat=(\d+) ts=(\d+) pd="
                          r"(\d+/\d+(?:,\d+/\d+){4})", data[2*i])
        ev = re.fullmatch(rf"q6-event {i} clk=(\d+) ab=(\d+) ib=(\d+) lat=(\d+) ts=(\d+)", data[2*i+1])
        if not pm or not ev:
            raise ValueError(f"unavailable or malformed ADSP sample {i}")
        ticks, version, latency, stamp = map(int, pm.groups()[:4])
        pd = [tuple(map(int, x.split("/"))) for x in pm[5].split(",")]
        clk, ab, ib, lat, ts = map(int, ev.groups())
        if (not lo <= ticks <= hi or (i and ticks <= rows[-1]["tick"]) or
                (0 < i < count-1 and ticks - rows[-1]["tick"] < 4 * 19200000) or
                max(version, latency, stamp, clk, lat, *(x for pair in pd for x in pair)) >= 2**32 or
                max(ticks, ab, ib, ts) >= 2**64 or (i and version != rows[-1]["version"])):
            raise ValueError(f"ADSP record outside its window or format at {i}")
        rows.append(dict(tick=ticks, version=version, latency=latency, stamp=stamp, pd=pd, clk=clk,
                         ab=ab, ib=ib, sysmon_latency=lat, ts=ts))
    return rows


def check_dsp_power(report):
    rows = dsp_power_samples(report)
    out = []
    for i, row in enumerate(rows):
        active = ",".join(f"{pid}/{n}" for pid, n in row["pd"] if n) or "none reported"
        ts = row["ts"]
        age = row["tick"] - ts
        if not ts or age < 0:
            age_text = "time unknown"
        elif i and ts == rows[i-1]["ts"]:
            age_text = "same timestamp"
        elif ts < rows[0]["tick"]:
            age_text = "before first sample"
        else:
            age_text = f"age {age/19200:.3f} ms"
        delta = (row["tick"] - rows[0]["tick"]) / 19200000
        out.append(f"ADSP +{delta:.3f}s clients={active} lat={row['latency']} "
                   f"last event clk={row['clk']} AB={row['ab']} IB={row['ib']} ({age_text})")
    return "\n".join(out)


def check_dsp_release(report):
    """A transition in both SMEM sources, with repeated in-window evidence."""
    rows = dsp_power_samples(report)
    first = rows[0]
    if (not any(n for _, n in first["pd"]) or not (first["ab"] or first["ib"]) or
            not 0 < first["ts"] <= first["tick"]):
        raise ValueError("no active ADSP baseline")
    # The DSPPM timestamp has only 32 bits. Limit its reconstruction to
    # a single turn of that counter, even on long-duration captures.
    if rows[-1]["tick"] - first["tick"] >= 1 << 32:
        raise ValueError("ambiguous ADSP event epoch")
    released = 0
    events = set()
    for i, sample in enumerate(rows[1:], 1):
        quiet = not any(n for _, n in sample["pd"]) and not sample["ab"] and not sample["ib"]
        if not quiet:
            if released:
                raise ValueError("ADSP clients or bandwidth returned after release")
            continue
        stamp = sample["tick"] - ((sample["tick"] - sample["stamp"]) & 0xffffffff)
        ts = sample["ts"]
        if (not first["tick"] < stamp <= sample["tick"] or not first["tick"] < ts <= sample["tick"] or
                ts < rows[i-1]["ts"] or (not released and ts <= rows[i-1]["tick"])):
            raise ValueError("stale or out-of-order ADSP release")
        released = released or i
        events.add(ts)
    if len(events) < 2:
        raise ValueError("need two distinct zero-bandwidth ADSP events")
    elapsed = (rows[released]["ts"] - first["tick"]) / 19200000
    return (f"ADSP first observed zero-bandwidth event +{elapsed:.3f}s, "
            f"{len(rows)-released} samples without active clients through final read, "
            f"{len(events)} distinct zero events")


def check_sleepstate(before, after):
    """The AP can verify its own writes, not whether SEE consumed them."""
    pattern = (r'"muyu-adsp-sleepstate" = "slot=(\d+) live=1 awake=1 pending=0 '
               r'sleep=(\d+) wake=(\d+) errors=0 see=(-1|0|1)"')
    slot, sleeps, wakes, old_see = map(int, field(before, pattern))
    new_slot, new_sleeps, new_wakes, see = map(int, field(after, pattern))
    if (slot != 1 or new_slot != slot or sleeps != wakes or
            (new_sleeps, new_wakes) != (sleeps + 1, wakes + 1)):
        raise ValueError("expected one matching ADSP sleepstate clear and restore")
    return (f"ADSP sleepstate bit 12 cleared and restored once in slot {slot}, "
            f"sleepstate_see bit 0: {old_see} -> {see} (not an ACK)")


def vx_window(report, phase):
    """Reassemble one stable 1 KiB snapshot, preserving zero words and slot positions."""
    rows = [line.split() for line in report.splitlines() if line.startswith(f"vx-window {phase} ")]
    if len(rows) != 16:
        raise ValueError(f"missing or unstable {phase} VX window")
    values = []
    for row in rows:
        if (len(row) != 19 or row[2] != f"{len(values):03d}" or
                not all(re.fullmatch("[0-9a-f]{8}", s) for s in row[3:])):
            raise ValueError(f"invalid {phase} VX window at word {len(values)}")
        values.extend(int(s, 16) for s in row[3:])
    if all(word == 0xffffffff for word in values):
        raise ValueError("VX reads are all ones")
    return values


def vx_records(words, columns, tag=0xcc):
    """Cliffs uses 32-byte rows for both monitors, regardless of the name count."""
    if not any(words):
        return {}
    mode, capacity = words[0] & 255, (words[0] >> 8) & 255
    shift = (words[1] >> 16) & 255
    stride = 8
    if (mode != tag or tag not in (0xcc, 0xaa) or not 0 < columns <= 28 or
            not words[1] or not capacity or shift >= 32 or
            2 + stride * capacity > len(words)):
        raise ValueError(f"unrecognized VX header {words[0]:#x}/{words[1]:#x}")
    samples = {}
    for i in range(2, 2 + capacity * stride, stride):
        if not words[i]:
            break
        timestamp = (words[i] << shift) & 0xffffffff
        if timestamp in samples:
            raise ValueError("ambiguous VX sample times")
        samples[timestamp] = b"".join(x.to_bytes(4, "little") for x in words[i+1:i+stride])[:columns]
    return samples


def rbsc_groups(audit, rows):
    """Return each RSC bit once. The firmware repeats bits for aliased slots."""
    try:
        fw = audit["aop"]
        digest = fw["sha256"]
        bits = fw["rbsc_bits"]
        names = audit["power"]["drv_names_cliffs"][1]
    except (KeyError, IndexError, TypeError) as exc:
        raise ValueError("RBSC needs a matching --aop and --vendor-boot audit") from exc
    if (digest != "ebad61e42e0c5a785811fd7c98574b1d1bceccae8b4cde3d992777a08d6a5f1e" or
            bits != [-1, -1, 0, -1, 1, 2, 3, 4, 5, 6, 7, 8, 8, 9, 9, 9, 10, 11, 12, 12, 12, 13, 13, 14, -1] or
            not isinstance(names, list) or len(names) != 15 or
            not all(isinstance(n, str) and n and n.isprintable() for n in names)):
        raise ValueError("unsupported RBSC firmware or group table")
    groups = []
    for bit, name in enumerate(names):
        slots = [i for i, value in enumerate(bits) if value == bit]
        if any(len({row[i] for i in slots}) != 1 for row in rows):
            raise ValueError(f"RBSC duplicate slots disagree for bit {bit}")
        groups.append((name, [row[slots[0]] for row in rows]))
    return groups


def check_vx(before, after, report, audit):
    """Report monitor observations separately from domain residency and causal attribution."""
    pattern = (r'"muyu-vx-monitor" = "pending=0 request=(\d+) restore=(\d+) '
               r'enter-rc=0 exit-rc=0 errors=0"')
    a, b = map(int, field(before, pattern))
    if a != b or tuple(map(int, field(after, pattern))) != (a + 1, a + 1):
        raise ValueError("unpaired VX monitor messages")
    try:
        power = audit["power"]
        digest = power["sha256"]["sys_pm_vx.ko"]
        names = power["drv_names_cliffs"][0]
    except (KeyError, IndexError, TypeError) as exc:
        raise ValueError("missing cliffs VX audit") from exc
    if (digest != "99ca81d4ad25f629b960aeaad20f0a58adb2fcae21bc6a4f38da4b441e594062" or
            not isinstance(names, list) or len(names) != 26 or
            not all(isinstance(n, str) and n.isprintable() and n for n in names)):
        raise ValueError("unsupported VX module or table")
    mode = "cxpc"  # legacy captures predate the mode property
    if any('"muyu-vx-mode"' in snap for snap in (before, after)):
        mode, end_mode = (field(snap, r'"muyu-vx-mode" = "(cxpc|rbsc)"') for snap in (before, after))
        if mode != end_mode:
            raise ValueError("VX monitor mode changed during sleep")
    tag = 0xaa if mode == "rbsc" else 0xcc
    label = mode.upper()
    entry, wake = (vx_window(report, phase) for phase in ("entry", "wake"))
    old = vx_records(entry, 28, tag)
    new = vx_records(wake, 28, tag)
    output = [f"{label} mailbox consumed, {len(old)} entry / {len(new)} wake records"]
    # The audited 1000 ms / flush 5 / ts_adj trace has a 32-bit timestamp
    # in AP counter units. Use modular subtraction across wrap and reject
    # samples outside the inner park interval or present on both edges.
    hz, lo, hi = map(int, field(report, r'^boundary hz=(\d+) entry=\d+,(\d+) wake=(\d+),\d+$'))
    if hz != 19200000 or not 0 < hi - lo < 1 << 32:
        raise ValueError("ambiguous VX clock interval")
    if any(any(buf) and (buf[0] != (0x1f00 | tag) or buf[1] != 0x050003e8) for buf in (entry, wake)):
        raise ValueError("VX header differs from the requested diagnostic")
    samples = [((tick - lo) & 0xffffffff, row) for tick, row in new.items() if tick not in old]
    if any(dt > hi - lo for dt, _ in samples):
        raise ValueError("VX timestamp outside the current park interval")
    rows = [row for _, row in samples]
    if any(any(row[25:]) or max(row[:25]) > 5 for row in rows):
        raise ValueError("unexpected cliffs VX padding or counter")
    if mode == "rbsc":
        groups = rbsc_groups(audit, rows)
    else:
        if any(any(row[:3]) for row in rows):
            raise ValueError("unexpected cliffs CXPC client index")
        groups = [(names[i], [row[i] for row in rows]) for i in range(3, 25)]
    if not rows:
        return output[0] + ", no new sample times; blockers unknown"
    times = [dt / hz for dt, _ in samples]
    output.append(f"{label} {len(rows)} records at {min(times):.3f}..{max(times):.3f} s after entry, " +
                  ("15 mapped bits, no DDR AUX bit" if mode == "rbsc" else "cliffs samples indices 3..24 only"))
    for index, (name, values) in enumerate(groups, 3):
        active = sum(v != 0 for v in values)
        # Always print the observed CXPC DDR AUX count, including a true
        # zero. A short window without fresh timestamps returned above.
        if active or mode == "rbsc" or index == 24:
            output.append(f"  {name}: {active}/{len(rows)} records, range {min(values)}..{max(values)}, "
                          f"total {sum(values)}/{5 * len(rows)}")
    if not any(any(values) for _, values in groups):
        output.append("  no nonzero counters")
    return "\n".join(output)


def ddr_table(data, phase):
    raw = field(data, rf'"muyu-ddr-{phase}" = <([0-9a-fA-F]{{808}})>')
    v = struct.unpack("<101I", bytes.fromhex(raw))
    if v[:2] != (0xa1157a75, 19) or v[2:18:4] != (0xd4, 0xd3, 0x11, 0xd0):
        raise ValueError("unrecognized cliffs DDR statistics")
    modes = [(v[i], v[i+1], v[i+2] | (v[i+3] << 32)) for i in range(2, 78, 4)]
    votes = {}
    for index, word in enumerate(v[78:]):
        if index in (11, 12, 13, 14, 15, 16, 17):
            expected = 0xffffdead if 12 <= index <= 14 else 0xdeaddead
            if word != expected:
                raise ValueError(f"DDR slot {index} has no expected firmware marker")
            continue
        # The firmware ANDs with 0xefffffff. Bit 29 (BCM VALID) is
        # retained, while qcom_stats exports just the two 14-bit fields.
        if word & (1 << 28):
            raise ValueError(f"invalid DDR slot {index}")
        if word:
            votes[index] = word
    return modes, votes


def check_ddr(before, after, report):
    old, new = (int(field(data, r'"muyu-ddr-sequence" = (\d+)')) for data in (before, after))
    pattern = r'"muyu-ddr-report" = "n=(\d+) entry=1,0,0,(\d+) wake=1,0,0,(\d+)"'
    n, entry, wake = map(int, field(after, pattern))
    hz, start, end = map(int, field(report, r'^boundary hz=(\d+) entry=(\d+),\d+ wake=\d+,(\d+)$'))
    if new != n or n != old + 1 or hz != 19200000 or not 0 < entry <= start < end <= wake:
        raise ValueError("DDR snapshots do not bracket this park interval")
    a, av = ddr_table(after, "entry")
    b, bv = ddr_table(after, "wake")
    out = [f"DDR query overhead outside park: {(start-entry)*1000/hz:.3f} ms before, "
           f"{(wake-end)*1000/hz:.3f} ms after"]
    # Firmware returns instantaneous votes, not the individual DRV votes
    # during power collapse. The CXPC index-to-name table is unrelated.
    for phase, votes in (("entry", av), ("wake", bv)):
        labels = [f"{i}={w:#x} ({(w >> 14) & 0x3fff},{w & 0x3fff})" for i, w in votes.items()]
        out.append(f"DDR {phase} nonzero DRV slots: " + (", ".join(labels) or "none"))
    changes, freq = [], []
    for i, ((name, count, ticks), (new_name, count2, ticks2)) in enumerate(zip(a, b)):
        if name != new_name or count2 < count or ticks2 < ticks:
            raise ValueError(f"DDR mode {i} changed identity or regressed")
        if count2 != count or ticks2 != ticks:
            changes.append(f"{name:#x} +{count2-count}/{ticks2-ticks}t")
        if (name >> 8) & 0xff == 1 and name >> 16 and ticks2 != ticks:
            freq.append((name >> 16, ticks2 - ticks))
    out.append("DDR mode deltas: " + (", ".join(changes) or "no change"))
    # OS4 accounts for each DDR mode separately from the frequency table.
    # A slow clock alone cannot show that the controller left mode 0xd0.
    mode_ticks = [(x[0], y[2] - x[2]) for x, y in zip(a[:4], b[:4])]
    mode_total = sum(ticks for _, ticks in mode_ticks)
    complete_modes = mode_total > 0 and abs(mode_total - (wake - entry)) <= hz // 100
    if complete_modes:
        out.append("DDR mode window: " + ", ".join(
            f"{name:#x} {ticks*1000/hz:.3f} ms ({ticks*100/mode_total:.2f}%)"
            for name, ticks in mode_ticks))
    else:
        out.append("DDR mode window incomplete; shares unavailable")
    # On a collapsing device the frequency rows cover the 0xd0 portion.
    # Only label this interval when both independent sums close. Always
    # state the denominator so a D0-only share cannot be read as wall time.
    total = sum(ticks for _, ticks in freq)
    active = mode_ticks[3][1]
    if (total and active and complete_modes and mode_total - active > hz // 100 and
            abs(total - active) <= hz // 100):
        label = f"DDR 0xd0 frequency window ({total*1000/hz:.3f} ms only)"
    elif total and abs(total - (wake-entry)) <= hz // 100:
        label = "DDR frequency window"
    else:
        label = None
    if label:
        out.append(label + ": " + ", ".join(
            f"{mhz} MHz {ticks*1000/hz:.3f} ms ({ticks*100/total:.2f}%)"
            for mhz, ticks in freq))
    else:
        out.append("DDR frequency window incomplete; shares unavailable")
    return "\n".join(out)


def check_ddr_collapse(after, report):
    """Corroborate completed 0x88 intervals with the separately sampled mode table."""
    a, _ = ddr_table(after, "entry")
    b, _ = ddr_table(after, "wake")
    start, stop = map(int, field(after, r'"muyu-ddr-report" = "n=\d+ entry=1,0,0,(\d+) wake=1,0,0,(\d+)"'))
    modes = [y[2] - x[2] for x, y in zip(a[:4], b[:4])]
    count = b[1][1] - a[1][1]
    hz, entry, wake = map(int, field(report, r'^boundary hz=(\d+) entry=\d+,(\d+) wake=(\d+),\d+$'))
    n0, a0, n1, last_in, last_out, a1 = map(int, field(
        report, r'^boundary ddr off=0x88 entry=(\d+),\d+,\d+,(\d+) wake=(\d+),(\d+),(\d+),(\d+)$'))
    if (hz != 19200000 or not 0 < start <= entry < wake <= stop or min(modes) < 0 or
            abs(sum(modes) - (stop - start)) > hz // 100):
        raise ValueError("DDR mode counters do not cover the measured interval")
    if (not 0 < count == n1 - n0 or not entry <= last_in < last_out <= wake or
            not 0 < a1 - a0 <= wake - entry or not modes[1]):
        raise ValueError("DDR 0xd3 and completed 0x88 sleep intervals do not agree")
    return (f"DDR collapse: {count} paired 0xd3 / 0x88 events, "
            f"{(a1-a0)*100/(wake-entry):.2f}% of CPU park in DDR sleep")


def check_video(before, after, require_decode=False):
    """Check VT counters at two snapshots. Only frame output proves hardware use."""
    def sample(data):
        if field(data, r'"muyu-display-mmcx-registered" = (Yes|No)') != "Yes":
            raise ValueError("display MMCX request not registered")
        def value(key):
            return int(field(data, rf'"piano-video-vt-{key}" = (\d+)'))
        if value("ready") != 1 or value("quarantine"):
            raise ValueError("VT unavailable or quarantined")
        return {k: value(k) for k in ("dec-frames", "enc-frames", "errors", "dropped", "refused")}

    if field(before, r'^kern.boottime: (.+)$') != field(after, r'^kern.boottime: (.+)$'):
        raise ValueError("different VT boots")
    old, new = sample(before), sample(after)
    delta = {k: new[k] - old[k] for k in old}
    if any(v < 0 for v in delta.values()) or any(delta[k] for k in ("errors", "dropped", "refused")):
        raise ValueError(f"VT counters regressed or errors increased: {delta}")
    if require_decode and not delta["dec-frames"]:
        raise ValueError("no new hardware decoded frames")
    return (f"VT endpoints ready, no new errors, drops or refusals, "
            f"hardware output +{delta['dec-frames']} decoded, +{delta['enc-frames']} encoded")


def check_gpu_rscc(before, after):
    def counters(text):
        line = field(text, r'^machdep\.muyu_gpu_suspend_stats: (.+)$')
        required = {"en": 1, "st": 0, "fail": 0, "abort": 0, "err": 0,
                    "pending": 0, "errors": 0, "pst": 0}
        for key, value in required.items():
            if int(field(line, rf'\b{key}=(-?\d+)\b')) != value:
                raise ValueError(f"unexpected GPU state {key}")
        gpu = tuple(int(field(line, rf'\b{k}=(\d+)\b')) for k in ("sus", "res"))
        rscc = tuple(map(int, field(line, r'\brscc=(\d+)/(\d+)\b')))
        if gpu != rscc or gpu[0] != gpu[1]:
            raise ValueError("unpaired GPU or RSCC actions")
        return gpu[0], line

    old, _ = counters(before)
    new, row = counters(after)
    status, ack = (int(x, 0) for x in field(row, r'\bstatus=(\w+) ack=(\w+)'))
    if (new != old + 1 or not status & (1 << 16) or not ack & 2 or
            not 0 <= status < 0xffffffff or not 0 <= ack < 0xffffffff):
        raise ValueError("missing GPU RSCC completion")
    return f"GPU RSCC suspend/resume {new}, sleep status={status:#x} wake ack={ack:#x}"


def check_display_rsc(before, after):
    def pair(text):
        row = field(text, r'"muyu-display-rsc-mode2" = "([^"]+)"')
        if not re.match(r'^(ready|up) enter=\d+ exit=\d+ armed=0 errors=0 ', row):
            raise ValueError(f"display Mode 2 did not complete: {row}")
        state, enter, leave, down, up = field(
            row, r'^(ready|up) enter=(\d+) exit=(\d+) armed=0 errors=0 down=(\w+) up=(\w+)\b')
        n, down, up = int(enter), int(down, 0), int(up, 0)
        if (n != int(leave) or (state == "ready") != (n == 0) or
                not 0 <= down < 0xffffffff or not 0 <= up < 0xffffffff or
                bool(down & 0x1000) != bool(n) or up & 0x1000):
            raise ValueError("invalid display Mode 2 acknowledgement")
        return n, down, up

    old, _, _ = pair(before)
    new, down, up = pair(after)
    if new != old + 1:
        raise ValueError("no fresh pair of display Mode 2 transitions")
    return f"Display RSC Mode 2 suspend/resume {new}, power control {down:#x} -> {up:#x}"


def check_sensor_drain(before, after):
    pattern = (r'"muyu-sensors-sleep" = "n=(\d+) service=([01]) needed=(\w+) '
               r'acked=(\w+) forced=(\w+) elapsed=(\d+)"')
    previous = int(field(before, pattern)[0]) if '"muyu-sensors-sleep"' in before else 0
    n, live, need, ack, forced, ms = (int(value, 0) for value in field(after, pattern))
    if n != previous + 1 or not live or forced or not need or need != ack or need & ~7:
        raise ValueError(f"sensor drain unconfirmed: n={n}, service={live}, "
                         f"needed={need:#x}, acked={ack:#x}, forced={forced:#x}")
    return f"Sensor DISABLE replies {ack:#x} in {ms} ms"


def check_sensor_resume(before, after, followup):
    """Prove fresh samples with a second reading *after* the DISABLE cycle."""
    for pattern in (r"^kern.boottime: (.+)$", r'"muyu-sensors-sleep" = "([^"]+)"',
                    r"suspends (\d+) \(aborted \d+\)"):
        if field(after, pattern) != field(followup, pattern):
            raise ValueError("sensor follow-up crosses a boot or suspend")
    clients = [field(data, r'"muyu-sensors-client" = "(apss|ssc)"') for data in (before, after, followup)]
    if len(set(clients)) != 1:
        raise ValueError("sensor client changed during suspend")
    samples = []
    for data in (after, followup):
        if field(data, r'"muyu-sensors-state" = "([^"]+)"') != "streaming":
            raise ValueError("sensor stream not restored")
        samples.append(int(field(data, r'"muyu-sensors-accel-rx" = (\d+)')))
    if not 0 < samples[0] < samples[1] <= 0xffffffff:
        raise ValueError("no fresh post-wake accelerometer samples")
    return f"Sensor client {clients[0]}, post-wake accel sequence {samples[0]} -> {samples[1]}"


def check_bus(before, after):
    old = int(field(before, r'"BusActiveSequence" = (\d+)'))
    sleep = int(field(after, r'"BusSleepSequence" = (\d+)'))
    if sleep != old + 1 or int(field(after, r'"BusActiveSequence" = (\d+)')) != sleep:
        raise ValueError("bus sleep and active results are from different cycles")
    expected = {"BusVoteConfirmed": "Yes", "BusVoteResult": "0", "BusRetryPending": "No",
                "BusSleepVoteResult": "0"}
    for key, value in expected.items():
        if field(after, rf'"{key}" = (\S+)') != value:
            raise ValueError(f"{key} not confirmed")
    return "Bus sleep and active results OK at sampling time"


def channel_summary(data, slots, require_sleep_done=False):
    """Decode the stock v3 DRV-2, channel 0. Do not equate channel and command ACKs."""
    def numbers(expr):
        result = tuple(int(v, 0) for v in field(data, "^" + expr + "$"))
        if any(not 0 <= x <= 0xffffffff for x in result):
            raise ValueError("DRV2 register out of range")
        return result

    header = numbers(r'drv2-channel valid=1 id=(\w+) cfg=(\w+) samples=(\d+) returns=(\d+) '
                     r'over=(\d+) invalid=0 rise=(\w+) fall=(\w+) seen=(\w+) busy=(\w+) pc-changes=(\d+)')
    ident, cfg, count, returns, over, rise, fall, seen, busy, changes = header
    if ((ident >> 16) & 255 != 3 or (cfg >> 12) & 63 < 8 or cfg >> 27 != 16 or
            count != returns + 2 or not 1 <= returns <= 128 or over or changes >= count):
        raise ValueError("unexpected or incomplete DRV2 sampling window")
    points = [numbers(rf'drv2-{tag} busy=(\w+) pc=(\w+) trigger=(\w+) done=(\w+) '
                      r'update=(\w+) channel=(\w+) enable=(\w+) irq=(\w+) active0=(\w+)')
              for tag in ("entry", "first", "wake")]
    a, b, c = (v[3] for v in points)
    if (any(0xffffffff in v[:-1] or (v[0] & ~busy) for v in points)
            or (a | b | c | rise | fall) & ~seen or seen != (a | rise)
            or (b & ~a | c & ~b) & ~rise or (a & ~b | b & ~c) & ~fall
            or rise & a & ~fall or fall & c & ~rise):
        raise ValueError("inconsistent DRV2 completion history")
    def state(bit):
        if rise & bit:
            return "new"
        if a & bit:
            return "pre-existing"
        return "unobserved"
    out = [f"DRV2 {ident:#x} channel 0 across {returns} CPU returns, sleep={state(2)} wake={state(1)} "
           f"COMPLETE={a:#x}/{b:#x}/{c:#x} PC changes={changes} busy={busy:#x}"]
    for tcs in (3, 4, 5, 6):
        group = slots["sleep-tcs" if tcs < 5 else "wake-tcs"]
        values = numbers(rf'drv2-bank tcs{tcs} en=(\w+) changed=0 bad=0 issue=(\w+) complete=(\w+) '
                         r'final-issue=(\w+) final-complete=(\w+) cmd0=(\w+)/(\w+) seen=(\w+) status=(\w+)')
        en, issue, done, last_issue, last_done, start, end, union, status = values
        expected = sum(1 << j for bank, j in group if bank == tcs)
        comparable = field(data, rf'^edge tcs{tcs} en=\w+/\w+ comparable=(\w+) ')
        if (en != expected or en != int(comparable, 0) or (issue | done | last_issue | last_done) & ~en
                or (start | end) & ~union or status == 0xffffffff or end == 0xffffffff
                or bool(end & 0x100) != bool(last_issue & 1) or bool(end & 0x10000) != bool(last_done & 1)):
            raise ValueError(f"inconsistent DRV2 TCS{tcs} activity")
        if en:
            out.append(f"DRV2 TCS{tcs} new issue={issue:#x} completion={done:#x} "
                       f"of {en:#x}, CMD_STATUS union={union:#x}")
        for (bank, j), (name, address, word) in group.items():
            if bank == tcs and address == 0x50000:
                out.append(f"  {name} TCS{bank}[{j}] commit={(word >> 30) & 1} payload={word & ~(1 << 30):#x} "
                           f"issue-edge={int(bool(issue & (1 << j)))} "
                           f"completion-edge={int(bool(done & (1 << j)))}")
    if require_sleep_done and not (rise & 2):
        raise ValueError(f"no fresh channel 0 SLEEP completion ({state(2)})")
    return out


AOP_POWER_TAGS = ("RSC_NEED", "DDR VOTE", "Enab DDR", "EnabDDR", "DDR_ON", "DDR  OFF",
                  "IDLE_CHK", "SYS_IDLE", "BCM_CHNG", "MMNoCOFF", "MMNOC_ON", "CNOC_ON",
                  "CNOC OFF", "AOP_TIME", "PDC_IRQ", "CXC_CHNG", "ICBASYNC", "DDR_LOG",
                  "SIGNALS", "WAITING")


def aop_summary(data):
    """Only report AOP's own resource requests, never reinterpret them as DDR DRV votes."""
    label, names, capacity = "AOP7", AOP_POWER_TAGS, 59

    def describe(tag, value):
        row = f"{names[tag]} value={value:#x}"
        if tag == 0:
            mask = (value >> 16) & 255
            row += f" requested={mask:#x} previous={(value >> 8) & 255:#x} ready={value & 255:#x} DDR-bits={mask & 6:#x}"
        return row

    meta = field(data, r"^aop7 valid=([01]) scans=(\d+) start=(\d+) end=(\d+) known=(\d+) "
                       r"changed=(\d+) full=(\d+) torn=(\d+) outside=(\d+) saved=(\d+) lost=(\d+) max-cost=(\d+)$")
    valid, scans, start, end, known, changed, full, torn, outside, saved, lost, cost = map(int, meta)
    rows = [v for v in data.splitlines() if v.startswith("aop7-")]
    if not valid:
        if rows:
            raise ValueError("invalid AOP trace contains records")
        return [label + " unavailable, no resource attribution"]
    hz, lo, hi = map(int, field(data, r"^boundary hz=(\d+) entry=\d+,(\d+) wake=(\d+),\d+$"))
    samples = int(field(data, r"^drv2-channel valid=1 .* samples=(\d+) "))
    if (hz != 19200000 or not lo <= start < end <= hi or end-start >= 1 << 32 or
            not 1 <= known <= capacity or scans != samples or not 3 <= scans <= 130 or
            not full*capacity <= changed <= capacity*(scans-1) or torn > scans*capacity or saved > 128 or cost > end-start):
        raise ValueError("inconsistent AOP interval or ring counts")
    counts, events = {}, []
    prior_count, prior = None, {}
    for row in rows:
        match = re.fullmatch(r"aop7-prior (\d+)", row)
        if match:
            if prior_count is not None or int(match[1]) > known:
                raise ValueError("invalid prior AOP count")
            prior_count = int(match[1])
            continue
        match = re.fullmatch(r"aop7-old (\d+) (\d+) ([0-5]) (\w+)", row)
        if match:
            slot, tick, tag = map(int, match.groups()[:3])
            arg = int(match[4], 0)
            if (prior_count is None or slot >= capacity or slot in prior or
                    not 0 < tick <= 0xffffffff or not 0 <= arg <= 0xffffffff):
                raise ValueError("invalid prior AOP event")
            prior[slot] = tick, tag, arg
            continue
        match = re.fullmatch(r"aop7-count (\d+) (\d+)", row)
        if match:
            tag, count = map(int, match.groups())
            if tag in counts or tag >= len(names) or not count:
                raise ValueError("unknown or duplicate AOP event count")
            counts[tag] = count
            continue
        match = re.fullmatch(r"aop7-ev (\d+) ([0-5]) (\w+)", row)
        if not match:
            raise ValueError("malformed AOP event")
        ticks, kind, value = int(match[1]), int(match[2]), int(match[3], 0)
        if ticks > end-start or value > 0xffffffff:
            raise ValueError("AOP event outside park or invalid data")
        events.append((ticks, kind, value))
    if prior_count is not None and len(prior) != prior_count:
        raise ValueError("missing prior AOP records")
    if (sum(counts.values()) + outside > changed or len(events) != saved or
            sum(counts.get(k, 0) for k in range(6)) != saved+lost or
            any(sum(k == tag for _, k, _ in events) > counts.get(tag, 0) for tag in range(6))):
        raise ValueError("AOP event count mismatch")
    events.sort(key=lambda e: e[0])
    out = [f"{label} scans={scans} new={changed} full={full} torn={torn} outside={outside} "
           f"lost={lost} max-read={cost*1e6/hz:.1f} us",
           label + " counts " + (", ".join(f"{names[k]}={v}" for k, v in sorted(counts.items()))
                                  or "no recognized fresh events")]
    # Physical ring order only. A raw pre-park timestamp may have wrapped
    # more than once. Never infer age or ownership from a previous record.
    if prior_count is not None:
        out.append(f"{label} pre-existing DDR records={prior_count} (excluded from park)")
        for slot, (tick, tag, arg) in sorted(prior.items()):
            out.append(f"{label} prior slot={slot} tick32={tick} {describe(tag, arg)}")
    for ticks, kind, value in events:
        out.append(f"{label} +{(start-lo+ticks)*1000/hz:.3f} ms {describe(kind, value)}")
    if full or lost or torn or outside:
        out.append(label + " coverage incomplete, report observed events only")
    return out


def mc0_summary(data, slots, n):
    """Verify the exact diagnostic stimulus separately from its DDR effect."""
    staged, checked, restored, en, tagged_wake = (
        int(x, 0) for x in field(data, r"^mc0-test staged=([01]) checked=([01]) restored=([01]) "
                                     r"enable=(\w+) wake=(\w+)$"))
    test = int(n == 2)
    if (staged, checked, restored) != (test, test, test):
        raise ValueError("MC0 probe missing, unexpected, unconfirmed or not restored")
    entries = slots["sleep-tcs"]
    wake = slots["wake-tcs"]
    expected = 0x600007f2 if test else 0x40000000
    if (entries.get((3, 0)) != ("MC0", 0x50000, expected) or
            wake.get((5, 0), ())[:2] != ("MC0", 0x50000) or
            any(sum(addr == 0x50000 for _, addr, _ in group.values()) != 1 for group in (entries, wake))):
        raise ValueError("unexpected MC0 slot, identity or value")
    for pos, (_, addr, word) in entries.items():
        val = word & ~(1 << 30) if ((addr >> 16) & 7) == 5 else word
        if pos != (3, 0) and val:
            raise ValueError("unexpected second sleep payload during MC0 probe")
    w = wake[5, 0][2]
    mask = sum(1 << j for t, j in entries if t == 3)
    if (en != test * mask or tagged_wake != test * w or
            w & 0xf0000000 != 0x60000000 or w & 0x3fff < 2034):
        raise ValueError("inconsistent MC0 wake value or enable mask")
    return f"MC0 diagnostic sleep={expected:#x} wake={w:#x} checked={checked} restored={restored}"


def dcvs_idle(report):
    """Verify the baseline for independently cached MC4 and SH5 power sets."""
    lines = [s for s in report.splitlines() if s.startswith("dcvs ")]
    if len(lines) != 2:
        raise ValueError("missing or repeated DCVS observations")
    values = []
    for phase, line in zip(("entry", "wake"), lines):
        m = re.fullmatch(rf"dcvs {phase} resolved=1 mc4=(\w+)/(\d+) sh5=(\w+)/(\d+) "
                         r"cache=0 boot=0 owned=0 tcs7=(\w+)/(\w+)/(\w+) words=(\w+) idle=1", line)
        if not m:
            raise ValueError(f"unresolved, in use or busy dcvs-fp resources at {phase}")
        mc, mv, sh, sv, status, enable, ctrl, words = (int(x, 0) for x in m.groups())
        if ((status, enable, ctrl, words) != (1, 0, 0, 0) or mc == sh or max(mv, sv) > 255 or
                any(not 0x50000 <= x < 0x60000 or x & 3 for x in (mc, sh))):
            raise ValueError("invalid DCVS resource or TCS 7 state")
        values.append((mc, mv, sh, sv))
    if values[0] != values[1]:
        raise ValueError("dcvs-fp mapping changed across suspend")
    return values[0]


def check_dcvs_pair(data, slots, n):
    """Check the two ordinary power sets separately from FAST_PATH and residency."""
    if int(n) < 3 or dcvs_idle(data) != (0x50058, 0, 0x5005c, 1) or slots["fast-path-tcs"]:
        raise ValueError("unexpected DCVS window, mapping or fast path")
    expected = (("MC4", 0x50058), ("SH5", 0x5005c))
    for kind, count, bank, idx, word, mask, response in (
            ("sleep-tcs", 23, 4, 5, 0x60000000, 0x7f, 0),
            ("wake-tcs", 15, 5, 13, 0x60000001, 0x7fff, 0x7fff)):
        commands = slots[kind]
        matched = {k: v for k, v in commands.items()
                   if v[0] in ("MC4", "SH5") or v[1] in (0x50058, 0x5005c)}
        if len(commands) != count or matched != {
                (bank, idx+i): (name, addr, word) for i, (name, addr) in enumerate(expected)}:
            raise ValueError(f"missing, duplicate or incorrect DCVS pair in {kind}")
        controls = re.findall(rf"^tcs{bank} enable=(\w+) wait=(\w+) control=(\w+) "
                              r"response=(\w+) invalid=(\w+)$", data, re.M)
        if len(controls) != 1 or tuple(int(x, 0) for x in controls[0]) != (mask, 0, 0, response, 0):
            raise ValueError(f"unexpected DCVS enable or response mask in {kind}")
    return "DCVS readback MC4/SH5 TCS4[5,6]=0x60000000 TCS5[13,14]=0x60000001"


def mc0_endpoint_summary(slots, after):
    """Compare the same BCM fields without inferring who held a vote during park."""
    # The QMP table is a snapshot. Compare VALID, average and peak only.
    # BCM's commit/response bits do not describe bandwidth. AOP discards bit 28.
    payload = (1 << 29) | 0x0fffffff
    words = []
    for group in ("sleep-tcs", "wake-tcs"):
        mc0 = [(name, addr, word) for name, addr, word in slots[group].values()
               if addr == 0x50000 or name == "MC0"]
        if not mc0:
            return "DDR DRV2 comparison unavailable (missing MC0 command)"
        if len(mc0) != 1 or mc0[0][:2] != ("MC0", 0x50000) or not 0 <= mc0[0][2] <= 0xffffffff:
            raise ValueError("ambiguous or invalid MC0 command in " + group)
        words.append(mc0[0][2] & payload)

    def compare(phase):
        _, votes = ddr_table(after, phase)
        v = votes.get(2, 0) & payload
        matches = [label for label, w in zip(("SLEEP", "WAKE"), words) if w == v]
        return f"{phase}={v:#x} ({'/'.join(matches) or 'different'})"

    return (f"DDR DRV2 vs MC0 payloads SLEEP={words[0]:#x} WAKE={words[1]:#x}: "
            f"{compare('entry')}, {compare('wake')} (endpoints only)")


def origin_slots(data):
    retained = int(field(data, r"^origin drv2=1 ncpt=16 retained=(\d+)$"))
    enable, words = {}, {}
    for row in data.splitlines():
        if not row.startswith("origin") or re.fullmatch(r"origin drv2=1 ncpt=16 retained=\d+", row):
            continue
        match = re.fullmatch(r"origin-enable ([0-6]) (\w+)", row)
        if match:
            bank, mask = int(match[1]), int(match[2], 0)
            if bank in enable or mask > 0xffff:
                raise ValueError("invalid initial DRV2 enable mask")
            enable[bank] = mask
            continue
        match = re.fullmatch(r"origin-word ([0-7]) (\d+) (\w+) (\w+) ([a-zA-Z0-9_+.?-]+)", row)
        if not match:
            raise ValueError("malformed initial DRV2 word")
        key = int(match[1]), int(match[2])
        addr, value = int(match[3], 0), int(match[4], 0)
        if key in words or key[1] >= 16 or not 0 < addr <= 0xffffffff or value > 0xffffffff:
            raise ValueError("invalid initial DRV2 slot")
        words[key] = match[5], addr, value
    if set(enable) != set(range(7)) or sum(t < 3 or t == 7 for t, i in words) != retained:
        raise ValueError("incomplete initial DRV2 scan")
    for t in range(7):
        present = sum(1 << i for bank, i in words if bank == t)
        if enable[t] & ~present or (t >= 3 and present != enable[t]):
            raise ValueError("initial DRV2 words disagree with enable mask")
    return enable, words, retained


def origin_summary(data, slots):
    """Compare the initial DRV2 sweep to a later plan without treating residual words as votes."""
    enable, words, retained = origin_slots(data)
    plans = []
    for group in ("sleep-tcs", "wake-tcs"):
        plan = {}
        for _, addr, value in slots[group].values():
            if addr in plan:
                raise ValueError(f"ambiguous initial comparison at {group} {addr:#x}")
            plan[addr] = value
        plans.append(plan)
    out = ["Initial DRV2 masks " + " ".join(f"TCS{t}={enable[t]:#x}" for t in range(7))
           + f", {retained} ACTIVE/FAST_PATH words (history only)"]
    for (t, i), (name, addr, value) in sorted(words.items()):
        if t < 3:
            kind = "ACTIVE enabled" if enable[t] & (1 << i) else "ACTIVE residue"
        elif t == 7:
            kind = "FAST_PATH history"
        else:
            kind = "SLEEP" if t < 5 else "WAKE"
        pair = "/".join(hex(plan[addr]) if addr in plan else "-" for plan in plans)
        out.append(f"Initial TCS{t}[{i}] {kind} {name}({addr:#x})={value:#x} -> sleep/wake {pair}")
    return out


def sn2_summary(data, slots, n, require_pair=False):
    """Check a temporary A1NOC vote pair independently of any DDR power result."""
    ready, requested, staged, checked, restored, blocked = map(int, field(
        data, r"^sn2-test ready=([0-3]) requested=([01]) staged=([01]) checked=([01]) "
              r"restored=([01]) blocked=([01])$"))
    trial = int(n in (2, 3))
    if require_pair and not trial:
        raise ValueError("SN2 trial requires suspend 2 or 3")
    if ready != 3 or blocked or (requested, staged, checked, restored) != (trial,) * 4:
        raise ValueError("SN2 trial missing quiescence, verification or restoration")
    check_sn2_history(data)
    return check_sn2_slots(data, slots, trial)


def check_key_sleep(before, after):
    """Require the policy to convert one display-on short press into system sleep."""
    pattern = (r"^machdep\.sm8750_policy: level \d+ \(acting\); display on; [^;]+; sleep on \(wake mask "
               r"[^)]+\); blanked 0; [^;]+; keys (\d+) \(blanks (\d+), wakes \d+, sleeps (\d+), supp (\d+)\);")
    old, new = (tuple(map(int, field(row, pattern))) for row in (before, after))
    if tuple(b - a for a, b in zip(old, new)) != (1, 0, 1, 0):
        raise ValueError("expected exactly one accepted power key sleep and no blank or suppressed keys")
    return "Power key requested system sleep once"


def a1noc_status(after):
    """Verify the per-cycle kernel result even if raw TCS tracing is off."""
    n, ufs, usb, request, stage, check, restore, blocked = map(int, field(
        after, r"; a1noc\(n=(\d+),ufs=([01]),usb=([01]),request=([01]),stage=([01]),"
               r"check=([01]),restore=([01]),blocked=([01])\)"))
    if not n or n != int(field(after, r"suspends (\d+)")):
        raise ValueError("stale A1NOC status")
    if not all((ufs, usb, request, stage, check, restore)) or blocked:
        raise ValueError("A1NOC pair not qualified, checked and restored")
    _, sleep, wake, _, _ = map(int, field(after, FLUSH_PATTERN))
    if (sleep, wake) != (22, 14):
        raise ValueError("A1NOC pair disagrees with the flush counts")
    return f"A1NOC suspend {n}: UFS and USB quiesced, SN2 checked and original plan restored"


def check_sn2_history(data):
    enable, words, retained = origin_slots(data)
    if (any(enable.values()) or retained != 16 or set(words) != {(0, i) for i in range(16)} or
            words[0, 3] != ("SN2", 0x50018, 0x213c44f0) or words[0, 7] != ("SN2", 0x50018, 0) or
            words[0, 4] != ("SN0", 0x50010, 0x613c44f0) or words[0, 8] != ("SN0", 0x50010, 0x60004001) or
            sum(addr in (0x50010, 0x50018) for _, addr, _ in words.values()) != 4):
        raise ValueError("unmatched initial SN2/SN0 history")


def check_sn2_slots(data, slots, trial):
    sleep, wake = slots["sleep-tcs"], slots["wake-tcs"]
    if (len(sleep), len(wake)) != (21 + trial, 13 + trial) or slots["fast-path-tcs"]:
        raise ValueError("unexpected SN2 trial command count")
    for t, count in enumerate((16, 5 + trial, 13 + trial, 0), 3):
        mask = (1 << count) - 1
        ctrl = tuple(int(i, 0) for i in field(
            data, rf"^tcs{t} enable=(\w+) wait=(\w+) control=(\w+) response=(\w+) invalid=(\w+)$"))
        if ctrl != (mask, 0, 0, mask if t == 5 else 0, 0):
            raise ValueError("SN2 trial control or response mask mismatch")
    if (sleep.get((3, 3)) != ("SN0", 0x50010, 0) or
            sleep.get((3, 4 + trial)) != ("SN3", 0x5001c, 0x40000000) or
            wake.get((5, 3)) != ("SN0", 0x50010, 0x20004001 if trial else 0x60004001)):
        raise ValueError("SN2 trial changed a neighbouring vote or VCD commit")
    for group, pos, val in ((sleep, (3, 4), 0), (wake, (5, 4), 0x613c44f0)):
        pair = {k: v for k, v in group.items() if v[0] == "SN2" or v[1] == 0x50018}
        if pair != ({pos: ("SN2", 0x50018, val)} if trial else {}):
            raise ValueError("unexpected SN2 identity, slot or payload")
    if any(word & ~(1 << 30) if addr >> 16 == 5 else word for _, addr, word in sleep.values()):
        raise ValueError("nonzero payload in SN2 sleep plan")
    return ("SN2 quiesced UFS + USB, sleep=0 wake=0x613c44f0, readback and restoration verified"
            if trial else "SN2 quiesced UFS + USB, baseline without a vote pair")


def vote_summary(data, after, require_flush=False, required=(), require_trace=False, require_sleep_done=False,
                 compare_ddr=False, require_dcvs_pair=False, require_sn2_pair=False):
    """Check the post-wake DRV2 report against one matching machdep.piano_sleep."""
    lines = data.strip().splitlines()
    n = field(after, r'suspends (\d+)')
    if not lines or lines[0] != f"suspend={n} drv2=1" or lines[-1] != "end":
        raise ValueError("missing, stale or incomplete DRV2 report")
    groups = {"sleep-tcs": (3, 4), "wake-tcs": (5, 6), "fast-path-tcs": (7,)}
    slots = {kind: {} for kind in groups}
    totals = {}
    chunks = {kind: 0 for kind in groups}
    for line in lines[1:-1]:
        if not line.startswith("piano-rpmh: suspend "):
            continue
        if not line.startswith(f"piano-rpmh: suspend {n} "):
            raise ValueError("mixed suspend numbers")
        m = re.fullmatch(r'piano-rpmh: suspend \d+ (sleep-tcs|wake-tcs|fast-path-tcs) \((\d+)(?:\.(\d+))?\): (.+)', line)
        if not m:
            continue
        kind, count, chunk, body = m.groups()
        if kind not in groups or int(chunk or 0) != chunks[kind]:
            raise ValueError("invalid TCS group or chunk sequence")
        chunks[kind] += 1
        if totals.setdefault(kind, int(count)) != int(count):
            raise ValueError("inconsistent TCS count")
        if count == "0" and body == "none":
            continue
        for item in body.split(", "):
            cmd = re.fullmatch(r'tcs(\d+)\[(\d+)\] ([^()]+)\((0x[0-9a-f]+)\)=(0x[0-9a-f]+)', item)
            if not cmd:
                raise ValueError(f"malformed TCS entry: {item}")
            tcs, index, name, addr, word = cmd.groups()
            key = int(tcs), int(index)
            if key in slots[kind] or key[0] not in groups[kind] or key[1] >= 16:
                raise ValueError(f"invalid or repeated TCS slot: {key}")
            slots[kind][key] = name, int(addr, 16), int(word, 16)
    if any(totals.get(kind) != len(words) for kind, words in slots.items()):
        raise ValueError("missing TCS group or slot")
    if require_flush:
        # check() verified a fresh flush. Without that check s/w can describe
        # an older plan reused from the cache rather than this transition.
        _, sleep, wake, _, _ = map(int, field(after, FLUSH_PATTERN))
        if (sleep, wake) != (totals["sleep-tcs"], totals["wake-tcs"]):
            raise ValueError(f"flush planned {sleep}/{wake} sleep/wake commands, "
                             f"read back {totals['sleep-tcs']}/{totals['wake-tcs']}")
    if re.search(r'; mmcx_last\([^)]*,sleep=zero\)', after):
        # Resolve the cmd-db name from the report. The same address must
        # identify exactly one SLEEP command, even if an alias is printed.
        addresses = {int(a, 16) for a in re.findall(r'\bmmcx\.lvl\((0x[0-9a-f]+)\)=', data)}
        if len(addresses) != 1 or 0 in addresses:
            raise ValueError("missing or conflicting mmcx.lvl addresses")
        mmcx = [(name, word) for name, addr, word in slots["sleep-tcs"].values() if addr in addresses]
        if mmcx != [("mmcx.lvl", 0)]:
            raise ValueError("mmcx_last=zero disagrees with SLEEP readback")

    # The kernel emits an explicit status even when a source is unavailable.
    # Both diagnostics can span multiple lines. Keep their original status.
    ddr = [line for line in lines if line.startswith(f"piano-rpmh: suspend {n} delta ddr-stats: ")]
    vx = [line for line in lines if line.startswith("piano-vx: wake ")]
    if not ddr or any(not line.split("delta ddr-stats: ", 1)[1].strip() for line in ddr):
        raise ValueError("missing DDR diagnostic")
    if not vx or not (vx[0].startswith("piano-vx: wake ro@") and vx[-1].endswith(")")
                      or vx[0] in ("piano-vx: wake off", "piano-vx: wake unavail", "piano-vx: wake unavail(all-ff)")):
        raise ValueError("missing or incomplete VX diagnostic")
    output = []
    controls = [row for row in lines if row.startswith("tcs")]
    if controls:
        seen = set()
        for row in controls:
            m = re.fullmatch(r'tcs([3-6]) enable=(\w+) wait=(\w+) control=(\w+) response=(\w+) invalid=(\w+)', row)
            if not m:
                raise ValueError(f"bad control report: {row}")
            tcs, enable, wait, control, response, invalid = (int(word, 0) for word in m.groups())
            expected = sum(1 << idx for group in slots.values() for bank, idx in group if bank == tcs)
            if tcs in seen or enable != expected or response & ~enable or invalid:
                raise ValueError(f"unexpected DRV2 control or MSGID: {row}")
            seen.add(tcs)
            output.append(row)
        if seen != {3, 4, 5, 6}:
            raise ValueError("incomplete control report")
        output.extend(row for row in lines if row.startswith(("loop ", "smem ")))
    for kind, words in slots.items():
        values = []
        for name, addr, word in words.values():
            # BCM bit 30 commits a VCD group even if the bandwidth vote is zero.
            value = word & ~(1 << 30) if ((addr >> 16) & 7) == 5 else word
            if value:
                values.append(f"{name}({addr:#x})={word:#x}")
        output.append(f"{kind} ({len(words)}) nonzero payloads: " + (", ".join(values) or "none"))
    output.extend(boundary_summary(lines, slots, required, after))
    if require_trace or require_sleep_done or any(row.startswith("drv2-") for row in lines):
        output.extend(channel_summary(data, slots, require_sleep_done))
    if any(row.startswith("origin") for row in lines):
        output.extend(origin_summary(data, slots))
    if require_sn2_pair or any(row.startswith("sn2-test") for row in lines):
        output.append(sn2_summary(data, slots, int(n), require_sn2_pair))
    if "; a1noc(" in after and ",check=1,restore=1,blocked=0)" in after:
        a1noc_status(after)
        if any(row.startswith("origin") for row in lines):
            check_sn2_history(data)
        output.append(check_sn2_slots(data, slots, 1))
    if any(row.startswith("aop7") for row in lines):
        output.extend(aop_summary(data))
    if any(row.startswith("mc0-test") for row in lines):
        output.append(mc0_summary(data, slots, int(n)))
    if require_dcvs_pair:
        output.append(check_dcvs_pair(data, slots, n))
    if compare_ddr and require_flush:
        output.append(mc0_endpoint_summary(slots, after))
    output.extend(ddr)
    output.extend(vx)
    return "\n".join(output)


def check(before, after, reason, depth, cpu=None, required=(), require_flush=False, require_mmcx=False,
          direct_key=False):
    def require(ok, msg):
        if not ok:
            raise ValueError(msg)

    def prop(data, name):
        return field(data, rf'"{re.escape(name)}" = (.+)$')

    def increase(pattern):
        return int(field(after, pattern)) - int(field(before, pattern))

    def delta(pattern, expected):
        change = increase(pattern)
        require(change == expected, f"{pattern} changed by {change}, expected {expected}")

    for pattern in (r'^kern.boottime: (.+)$', r'^(\d+)$'):
        require(field(before, pattern) == field(after, pattern), f"boot or WindowServer changed ({pattern})")
    for data in (before, after):
        for name, value in {
            "muyu-display-depth": str(depth), "muyu-display-phase": '"active"',
            "piano-dpu-panel": '"awake"', "piano-display-scanout": "Yes",
            "piano-display-power": "Yes",
        }.items():
            require(prop(data, name) == value, f"expected {name} = {value}")
        require(int(field(data, r'"brightness"=\{[^}]*"value"=(\d+)')) > 0, "backlight off")

    delta(r'suspends (\d+)', 1)
    delta(r'aborted (\d+)', 0)
    for source in ("power-key", "timer"):
        delta(rf'\b{source} (\d+)\b', int(source == reason))
    if direct_key:
        require(reason == "power-key", "direct key verification requires --reason power-key")
        delta(r'irqs hall:\d+ pon:(\d+)', 1)
        delta(r'\brescue:(\d+)', 0)
    if cpu:
        level = CPU_STATES.index(cpu)
        for data in (before, after):
            require(field(data, r'machdep.piano_sleep: on; state (\d+),') == str(level), "CPU level mismatch")
            if level:
                require(field(data, r'state \d+, pd=(\d+),') == "1", "power-down disabled")
        # Secondary CPUs can park in rail-pc before the last CPU selects a domain state.
        # The display sequencer may also publish pc=0x... in its own IORegistry row.
        entries = {name: increase(rf'^machdep\.piano_sleep: .*; states(?: [^ \n]+)*? {name}=(\d+)\b')
                   for name in CPU_STATES}
        require(entries[cpu] > 0, f"no increase in {cpu}")
        require(all(n >= 0 for n in entries.values()), "state counters decreased")
        require(not any(entries[name] for name in CPU_STATES[level+1:]), "deeper state than requested")
        direct = {}
        if level:
            if "pd_direct=" in before or "pd_direct=" in after:
                pattern = r'^machdep\.piano_sleep: .*; pd_direct=(\d+/\d+/\d+/\d+/\d+)(?=;|$)'
                lo, hi = (list(map(int, field(s, pattern).split("/"))) for s in (before, after))
                for name, a, b in zip(CPU_STATES[1:], lo, hi):
                    require(0 <= b-a <= entries[name], f"inconsistent {name} direct returns")
                    direct[name] = b-a
                require(entries[cpu] > direct[cpu], f"no reset resume at {cpu}")
            delta(r'pd_resumes=(\d+)', sum(entries.values()) - entries["wfi"] - sum(direct.values()))
            delta(r'pd_resumes=\d+, err=(\d+)', 0)
            delta(r'pd_resumes=\d+, err=\d+, denied=(\d+)', 0)
        summary = ", ".join(f"{name} +{n}" for name, n in entries.items() if n)
        if sum(direct.values()):
            summary += " (direct returns " + ", ".join(f"{k} +{v}" for k, v in direct.items() if v) + ")"
    else:
        summary = "CPU unchecked"
    for name in ("cold-sleeps", "cold-wakes", "cold-failures", "frame-stalls"):
        expected = int(depth == 2 and name in ("cold-sleeps", "cold-wakes"))
        delta(r'"piano-dpu-' + name + r'" = (\d+)', expected)
    delta(r'"muyu-display-restored" = (\d+)', 0)
    if depth == 2:
        diag = prop(after, "piano-dpu-cold-diag")
        for index in (1, 2):
            frames = field(diag, rf'i{index}\(df=(\d+),')
            require(int(frames) > 0, f"INTF{index} frame counter did not advance")
    ms, last = field(after, r'last (\d+) ms by ([\w-]+),')
    require(int(ms) > 0 and last == reason, f"last suspend {ms} ms by {last}")
    require(prop(after, "piano-wake-reason") == f'"{reason}"', "PMRD reason mismatch")
    expected = "Yes" if reason == "power-key" else "No"
    require(prop(after, "muyu-wake-promoted") == expected, "PMRD promotion mismatch")
    if require_flush:
        require(field(after, r'rpmh_flush=(\d+)') == "1", "RPMh flush disabled")
        old, _, _, old_busy, old_err = map(int, field(before, FLUSH_PATTERN))
        new, sleep, wake, busy, err = map(int, field(after, FLUSH_PATTERN))
        require(new == old + 1 and busy == old_busy and err == old_err,
                "expected one successful RPMh flush, no busy/error increase")
        require(sleep and wake, "empty RPMh sleep or wake command list")
        summary += f", RPMh flush +1 ({sleep} sleep, {wake} wake commands)"
    rpmh = rpmh_delta(before, after, required)
    summary += mmcx_status(after, require_mmcx)
    return (f"{ms} ms by {reason}, display depth {depth}, {summary}. "
            f"Snapshot window: {apss_delta(before, after)}, RPMh {rpmh}. Verify image visually.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--depth", required=True, type=int, choices=(0, 2))
    parser.add_argument("--reason", required=True, choices=("timer", "power-key"))
    parser.add_argument("--require-rtc-timer", action="store_true",
                        help="Verify RTC maintenance and a terminal RTC alarm or the kernel timer deadline")
    parser.add_argument("--key-sleep", action="store_true",
                        help="Require exactly one power-key sleep request in the policy counters")
    parser.add_argument("--direct-key", action="store_true",
                        help="Require one PON interrupt and no recovered key (also verify the screen)")
    parser.add_argument("--require-adsp", action="store_true",
                        help="Require matching ADSP driver and kernel handover evidence from one boot")
    parser.add_argument("--require-adsp-resources", action="store_true",
                        help="Check paired DSPPM and SysMon records from the same park window")
    parser.add_argument("--require-adsp-release", action="store_true",
                        help="Require active ADSP clients at park and repeated fresh zero events before wake")
    parser.add_argument("--require-sleepstate", action="store_true",
                        help="Require one paired AP-to-ADSP sleepstate transition")
    parser.add_argument("--vx-audit", type=Path,
                        help="Check CXPC or RBSC monitor transactions against stock-sleep-audit.py JSON")
    parser.add_argument("--require-ddr-collapse", action="store_true",
                        help="Require new DDR sleep intervals and the same number of firmware 0xd3 events")
    parser.add_argument("--require-ddr-query", action="store_true",
                        help="Require both stock DDR query snapshots bracketing CPU park")
    parser.add_argument("--require-vt", action="store_true",
                        help="Require VT readiness and registered display power at both endpoints, no new errors")
    parser.add_argument("--require-vt-decode", action="store_true",
                        help="Additionally require new hardware decoded frames between snapshots")
    parser.add_argument("--require-rscc", action="store_true",
                        help="Require matched GPU sleep and wake requests and RSCC acknowledgments")
    parser.add_argument("--require-sde-mode2", action="store_true",
                        help="Require one display RSC Mode 2 entry and exit with new power acknowledgments")
    parser.add_argument("--require-rpmh-trace", action="store_true",
                        help="Require an intact DRV2 channel trace including CPU returns")
    parser.add_argument("--require-rpmh-origin", action="store_true",
                        help="Require the initial DRV2 slot history and this suspend's verified readback")
    parser.add_argument("--require-sn2-pair", action="store_true",
                        help="Require the guarded SN2 trial, paired readback and original plan restoration")
    parser.add_argument("--require-a1noc", action="store_true",
                        help="Require the per-cycle A1NOC handoff, readback and restoration")
    parser.add_argument("--require-trace-off", action="store_true",
                        help="Require an explicit disabled vote report and use snapshot counters only")
    parser.add_argument("--require-dcvs-idle", action="store_true",
                        help="Require matching MC4/SH5 mapping and empty, idle TCS 7 at both edges")
    parser.add_argument("--require-dcvs-pair", action="store_true",
                        help="Verify a fresh MC4/SH5 sleep and wake plan, independently of DDR residency")
    parser.add_argument("--require-sleep-complete", action="store_true",
                        help="Require a new channel 0 SLEEP completion edge in this suspend")
    followup = parser.add_mutually_exclusive_group()
    followup.add_argument("--sensor-followup", type=Path,
                          help="Require DISABLE replies and new accelerometer data in a second awake snapshot")
    followup.add_argument("--wake-followup", type=Path,
                          help="Recheck system and display after wake. Include selected VT, sensor, bus and GPU checks")
    parser.add_argument("--require-sensors", action="store_true",
                        help="Require matched DISABLE replies for every requested sensor stream")
    parser.add_argument("--require-bus", action="store_true",
                        help="Require an acknowledged current bus vote and a successful sleep request")
    parser.add_argument("--cpu", choices=CPU_STATES)
    parser.add_argument("--require-flush", action="store_true",
                        help="Require a fresh RPMh flush during this window, not merely an enabled boot flag")
    parser.add_argument("--require-mmcx", action="store_true",
                        help="Require the MMCX release gate and a single zero-valued sleep slot")
    parser.add_argument("--require-domain", choices=DOMAINS, action="append", default=[],
                        help="Require both new entries and increased residency (repeatable)")
    parser.add_argument("--votes", type=Path, help="Matching sysctl -n machdep.piano_sleep_votes report")
    parser.add_argument("--power", choices=("battery", "connected"),
                        help="Check the source and gauge files beside a sleep-window.sh capture")
    args = parser.parse_args()
    if args.require_rtc_timer and args.reason != "timer":
        parser.error("--require-rtc-timer needs --reason timer")
    if args.require_ddr_collapse:
        args.require_ddr_query = True
        if "ddr" not in args.require_domain:
            args.require_domain.append("ddr")
    if args.require_dcvs_pair:
        args.require_dcvs_idle = args.require_flush = args.require_rpmh_trace = args.require_mmcx = True
    if args.require_sn2_pair:
        args.require_rpmh_origin = args.require_dcvs_idle = args.require_mmcx = True
    if args.require_a1noc:
        args.require_flush = args.require_mmcx = True
    if args.require_rpmh_origin:
        args.require_flush = args.require_rpmh_trace = True
    if args.require_trace_off and (args.require_rpmh_trace or args.require_sleep_complete or
                                   args.require_dcvs_idle or args.require_adsp or args.require_adsp_resources or
                                   args.require_adsp_release or args.require_ddr_query or args.vx_audit):
        parser.error("requested diagnostics require vote tracing")
    try:
        after, embedded, votes = args.after.read_text().partition("--- piano_sleep_votes ---\n")
        if embedded and args.votes:
            raise ValueError("vote report already present in the after snapshot")
        if args.require_rpmh_origin and (not embedded or "\norigin drv2=" not in votes):
            raise ValueError("initial DRV2 history missing from embedded vote report")
        before = args.before.read_text()
        display_rsc = check_display_rsc(before, after) if args.require_sde_mode2 else None
        summary = check(before, after, args.reason, args.depth,
                        args.cpu, args.require_domain, args.require_flush, args.require_mmcx, args.direct_key)
        awake = args.wake_followup.read_text() if args.wake_followup else None
        if awake is not None:
            # The first post-wake snapshot often precedes the first video frame.
            # Keep it for residency and verify the same sleep again after the
            # display and other clients have had time to resume.
            check(before, awake, args.reason, args.depth, args.cpu, args.require_domain,
                  args.require_flush, args.require_mmcx, args.direct_key)
            timing = r'last (\d+) ms by ([\w-]+), total (\d+) ms'
            if field(after, timing) != field(awake, timing):
                raise ValueError("wake follow-up describes another sleep")
            if args.require_rscc:
                check_gpu_rscc(before, awake)
            if args.require_sde_mode2:
                check_display_rsc(before, awake)
            if args.require_bus:
                check_bus(before, awake)
            if args.require_a1noc:
                a1noc_status(awake)
            summary += "\nWake follow-up: same sleep, boot and WindowServer, display active"
        if args.key_sleep:
            summary += "\n" + check_key_sleep(before, after)
        if args.require_rtc_timer:
            summary += "\n" + check_rtc_timer(before, after)
        if args.require_a1noc:
            summary += "\n" + a1noc_status(after)
        if args.require_trace_off:
            if not embedded or votes.strip() != "disabled":
                raise ValueError("expected the embedded tracing-disabled marker")
            summary += "\nVote tracing disabled. Residency covers the full snapshot interval."
        elif embedded or args.votes:
            report = votes if embedded else args.votes.read_text()
            summary += "\n" + vote_summary(report, after, require_flush=args.require_flush, required=args.require_domain,
                                            require_trace=args.require_rpmh_trace,
                                            require_sleep_done=args.require_sleep_complete,
                                            compare_ddr=args.require_ddr_query and bool(embedded),
                                            require_dcvs_pair=args.require_dcvs_pair,
                                            require_sn2_pair=args.require_sn2_pair)
        elif args.require_rpmh_trace or args.require_sleep_complete:
            raise ValueError("DRV2 trace verification needs a vote report")
        if args.require_dcvs_idle:
            if not embedded:
                raise ValueError("DCVS checks need an embedded vote report")
            mc, mv, sh, sv = dcvs_idle(votes)
            summary += f"\nDCVS MC4={mc:#x} VCD {mv} SH5={sh:#x} VCD {sv} TCS 7 observed idle"
        if args.require_adsp or args.require_adsp_resources or args.require_adsp_release:
            if not embedded:
                raise ValueError("ADSP verification needs an embedded vote report")
            summary += "\n" + check_adsp(before, after, votes)
            if args.require_adsp_resources or args.require_adsp_release:
                summary += "\n" + check_dsp_power(votes)
            if args.require_adsp_release:
                summary += "\n" + check_dsp_release(votes)
        if args.require_sleepstate:
            summary += "\n" + check_sleepstate(before, after)
        if args.vx_audit:
            if not embedded:
                raise ValueError("VX verification needs an embedded vote report")
            summary += "\n" + check_vx(before, after, votes, json.loads(args.vx_audit.read_text()))
        if args.require_ddr_query:
            if not embedded:
                raise ValueError("DDR verification needs an embedded vote report")
            summary += "\n" + check_ddr(before, after, votes)
            if args.require_ddr_collapse:
                summary += "\n" + check_ddr_collapse(after, votes)
        if args.require_vt or args.require_vt_decode:
            summary += "\n" + check_video(before, after, args.require_vt_decode and awake is None)
            if awake is not None:
                check_video(after, awake)
                summary += "\nIncluding follow-up: " + check_video(before, awake, args.require_vt_decode)
        if args.require_rscc:
            summary += "\n" + check_gpu_rscc(before, after)
        if display_rsc:
            summary += "\n" + display_rsc
        if args.require_sensors or args.sensor_followup:
            summary += "\n" + check_sensor_drain(before, after)
        if args.sensor_followup:
            summary += "\n" + check_sensor_resume(before, after, args.sensor_followup.read_text())
        elif awake is not None and args.require_sensors:
            summary += "\n" + check_sensor_resume(before, after, awake)
        if args.require_bus:
            summary += "\n" + check_bus(before, after)
        if args.power:
            if (args.before.resolve().parent != args.after.resolve().parent
                    or args.before.name != "before" or args.after.name != "after" or not embedded):
                raise ValueError("power verification requires the paired sleep-window.sh files")
            sleep_ms = int(field(after, r'last (\d+) ms by [\w-]+,'))
            target = args.after.parent / "standby-seconds"
            if target.exists() and (args.reason != "timer" or any(
                    int(field(s, r'^machdep\.piano_sleep: .* max (\d+) s;')) != int(target.read_text())
                    for s in (before, after))):
                raise ValueError("standby wake reason or configured timer mismatch")
            summary += "\n" + power_window(args.after.parent, args.power, sleep_ms)
        print(summary)
    except (OSError, ValueError) as error:
        parser.error(str(error))
