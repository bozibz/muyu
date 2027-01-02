#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-3-Clause
"""Read-only OS4.0.4.0 O81 amplifier evidence. No hardware or audio I/O."""

import argparse
import hashlib
import json
import os
import re
import stat
import struct
import sys


PINS = {
    "acf": (5328, "3a30a3037bdc0ee0121bd8b1dc2af7fa3233f0df797a871c72e5b16b7ea63aa1"),
    "driver": (659288, "24aa1b845254f8939b1e3505876af16bf1f0feea497d24af3a8ed4335392c390"),
    "acdb": (3310570, "2bcae6eeab2edb2b59f641ec4bfe7409cb33ad63ffb57b27e3da121c657fb2cf"),
}
PROFILES = {0: "Music", 6: "Bypass", 10: "Receiver"}
SLOTS = [2, 0, 1, 3]  # channel index -> TDM slot
SK_OFFSET = 0x1F068A
SK_LENGTH = 15584


class Mismatch(ValueError):
    """Fixed diagnostics only. No input contents or paths in the output."""


def require(ok, reason):
    if not ok:
        raise Mismatch(reason)


def read_input(role, path):
    before = os.lstat(path)
    require(stat.S_ISREG(before.st_mode), "not_regular")
    n = before.st_size
    require(0 < n <= 4 * 1024 * 1024 and (role not in PINS or n == PINS[role][0]), "file_size")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        now = os.fstat(fd)
        require(stat.S_ISREG(now.st_mode) and os.path.samestat(before, now), "file_changed")
        data = stream.read(n + 1)
        after = os.fstat(fd)
    require(n == len(data) == after.st_size and before.st_mtime_ns == after.st_mtime_ns,
            "file_changed")
    if role in PINS:
        require(hashlib.sha256(data).hexdigest() == PINS[role][1], "other_build")
    return data


def word(data, p):
    return struct.unpack_from("<I", data, p)[0]


def crc8(block):
    total = 0
    for byte in block:
        total ^= byte
        for _ in range(8):
            total = (total >> 1) ^ (0x8C if total & 1 else 0)
    return total


def directory(data, sk=False):
    # The register ACF and the SKTune parameter use different directory
    # versions, entry sizes and section types despite the common magic.
    count, stride, version = (1, 96, 0x1000000) if sk else (16, 64, 1)
    require(len(data) >= 80 + count * stride and word(data, 0) == 0x0A15F908, "acf_header")
    require(data[4:28].rstrip(b"\0") == (b"SKTune" if sk else b"A2113"), "acf_project")
    require(struct.unpack_from("<4I", data, 52) == (count * stride, count, 80, version),
            "acf_directory")
    cursor = 80 + count * stride
    for i in range(count):
        p = 80 + i * stride
        mode, model, ch, bus, addr, pid, kind, n, start, checksum = struct.unpack_from(
            "<I16s4H4I", data, p)
        require(bus == addr == 65535 and start == cursor and 0 < n <= len(data) - start,
                "section_bounds")
        block = data[start:start + n]
        require(crc8(block) == checksum, "section_crc")
        if sk:
            require((mode, model.rstrip(b"\0"), ch, pid, kind, n, start) ==
                    (1, b"awinic", 65535, 0, 1, 15408, 176) and
                    data[p + 44:p + 76].rstrip(b"\0") == b"default", "sktune_descriptor")
        else:
            require(mode == 2 and model.rstrip(b"\0") == b"aw88261" and ch == i // 4 and
                    (pid, kind, n) == ((6, 4, 292), (0, 10, 180), (0, 4, 292),
                                        (10, 4, 292))[i % 4], "acf_descriptor")
            require(word(block, 0) == sum(block[4:]), "section_sum")
        cursor += n
        yield ch, pid, kind, block
    require(cursor == len(data), "trailing_data")


def voltage_band(rows, mv, previous=None):
    # aw_monitor_get_data_from_table. With one sample and alpha 1000,
    # the filtered input equals the current sample. The first lookup
    # checks the lower threshold only. Later gaps retain the old row.
    return next((i for i, (lo, hi, *_) in enumerate(rows)
                 if mv >= lo and (previous is None or mv <= hi)), previous)


def voltage_sweep(rows):
    gaps = []
    above = 0
    for adc in range(1024):
        mv = adc * 6025 // 1023
        first = voltage_band(rows, mv)
        require(first is not None, "initial_voltage")
        found = {voltage_band(rows, mv, i) for i in range(len(rows))}
        if len(found) == 1:
            require(found == {first}, "voltage_consistency")
        else:
            require(found == set(range(len(rows))), "voltage_hold")
            if mv > rows[0][1]:
                above += 1
            else:
                gaps.append([adc, mv])
    require(gaps == [[629, 3704], [663, 3904], [697, 4105]] and above == 174, "voltage_gaps")
    return dict(adc_codes=1024, gap_codes_mv=gaps, above_top=above, hardware_change=False)


def check_monitor(m):
    require(len(m) == 180 and word(m, 4) == 0x10100 and m[8:16] == b"AW88261\0",
            "monitor_format")
    period, samples, flags, ta, tn, ts, to, va, vn, vs, vo = struct.unpack_from("<11I", m, 28)
    require((period, samples, flags) == (1000, 1, 0x5D), "monitor_policy")
    require(ta == va == 1000 and tn == vn == 4 and ts == vs == 12 and
            to == 84 and vo == to + tn * ts and vo + vn * vs == len(m), "monitor_tables")
    # Both tables exist. Only the voltage input is enabled in this release.
    for offset in (to, vo):
        last = 32768
        for i in range(4):
            lo, hi = struct.unpack_from("<hh", m, offset + 12 * i)
            require(lo <= hi < last, "monitor_band_order")
            last = lo
    voltage = list(struct.iter_unpack("<hhHHI", m[vo:]))
    require([r[0] for r in voltage] == [4110, 3910, 3710, 0] and
            [r[1] for r in voltage] == [5000, 4100, 3900, 3700] and
            [r[3] for r in voltage] == [0, 4, 8, 16], "voltage_policy")
    return dict(period_ms=period, samples=samples, flags=hex(flags),
                voltage=bool(flags & 64), temperature=bool(flags & 32),
                bands_mv_steps=[[r[0], r[1], r[3]] for r in voltage], sweep=voltage_sweep(voltage),
                voltage_bands=vn, temperature_bands=tn)


def compare_channels(profiles):
    require(set(profiles) == {(ch, pid) for ch in range(4) for pid in PROFILES}, "profile_set")
    ref = profiles[0, 0]
    require(len(ref) == 57 and {5, 6, 7, 8, 0x54} <= ref.keys() and
            all(list(p) == list(ref) for p in profiles.values()), "register_set")
    result = {}
    for pid, name in PROFILES.items():
        group = [profiles[ch, pid] for ch in range(4)]
        changes = {r for r in ref if len({regs[r] for regs in group}) > 1}
        require(changes == ({6, 7} if pid == 10 else {6, 7, 8, 0x54}), "channel_delta")
        result[name] = [hex(r) for r in sorted(changes)]
    for ch in range(4):
        music, bypass = profiles[ch, 0], profiles[ch, 6]
        require({r for r in ref if music[r] != bypass[r]} == {5} and
                (music[5] & 1023, bypass[5] & 1023, profiles[ch, 10][5] & 1023) ==
                (17, 23, 34) and music[5] >> 10 == bypass[5] >> 10, "profile_delta")
        require((music[7] >> 8) & 3 == SLOTS[ch], "slot_mapping")
    return result


def check_acf(data):
    profiles, monitors = {}, []
    for ch, pid, kind, block in directory(data):
        if kind == 10:
            monitors.append(block)
            continue
        require(block[24:32] == b"AW88261\0" and struct.unpack_from("<II", block, 32) == (2, 2)
                and word(block, 60) == 57, "register_format")
        profiles[ch, pid] = dict(struct.iter_unpack("<HH", block[64:]))
    require(len(monitors) == 4 and all(m == monitors[0] for m in monitors), "monitor_mismatch")
    return dict(register_profiles=len(profiles), slots_by_channel=SLOTS,
                changed_registers=compare_channels(profiles), monitor=check_monitor(monitors[0]),
                dsp_sections=0), profiles


def check_tune_body(body):
    require(len(body) == 15408 and word(body, 0x240) == 48000 and
            body[0x258:0x260] == b"default\0", "sktune_layout")
    require(all(pos + 4 + word(body, pos) == len(body) for pos in (0x250, 0x274)),
            "sktune_length")
    pos, differences = 0x278, []
    # These labels are raw fields. Their meaning and the correspondence
    # between the two indices and the physical drivers are undocumented.
    for label, second, size in ((11, 1, 2356), (4, 2, 4992)):
        pair = []
        for index in (0, 1):
            require(struct.unpack_from("<5I", body, pos) == (label, second, index, 0, size),
                    "sktune_record")
            pos += 20
            pair.append(body[pos:pos + size])
            pos += size
        changes = [i for i in range(0, size, 4) if word(pair[0], i) != word(pair[1], i)]
        require(changes == ([] if label == 11 else [0x5A0, 0x688]), "sktune_pair_delta")
        differences.append(len(changes))
    require(pos == len(body), "sktune_tail")
    return dict(records=4, record_payloads=[2356, 4992], changed_words_per_pair=differences,
                sample_rate_field=48000)


def check_acdb(data):
    # Check the fixed release's SKTune parameter only. Module ownership
    # and active route selection require the separate ACDB graph decoder.
    require(len(data) == PINS["acdb"][0] and word(data, SK_OFFSET - 4) == SK_LENGTH,
            "acdb_pool")
    require(struct.unpack_from("<8I", data, 0x117BA) ==
            (0x4040, 0x10013D11, 0x4040, 0x10013D12, 0x4040, 0x10013D2F, 0x4040, 0x10013D30),
            "acdb_parameters")
    sk = data[SK_OFFSET:SK_OFFSET + SK_LENGTH]
    sections = list(directory(sk, sk=True))
    return dict(instance="4040", parameter="10013d12", bytes=len(sk),
                **check_tune_body(sections[0][3]))


def check_driver(data):
    # The build digest pins the section layout and split BTF string base.
    require(data[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<HH", data, 16) == (1, 183)
            and b"aw882xx_acf.bin\0" in data and b"aw_pid_2113_set_volume\0" in data,
            "driver_identity")
    btf = 0x7A622
    require(data[btf:btf + 4] == b"\x9f\xeb\x01\0", "btf_header")
    types = btf + word(data, btf + 4)
    strings = types + word(data, btf + 16)

    def btf_name(off):
        rel = off - 0x23E644
        if not 0 <= rel < word(data, btf + 20):
            return b""  # external vmlinux string
        return data[strings + rel:strings + rel + 80].split(b"\0", 1)[0]

    def members(offset, kind, size):
        p = types + offset
        info = word(data, p + 4)
        require(((info >> 24) & 31) == kind and word(data, p + 8) == size, "btf_type")
        step = 12 if kind == 4 else 8
        result = {}
        for i in range(info & 65535):
            at = p + 12 + i * step
            name = btf_name(word(data, at))
            if name:
                result[name] = word(data, at + 8) // 8 if kind == 4 else word(data, at + 4)
        return result

    sections = members(0x1B6B4, 6, 4)
    require([sections.get(b"ACF_SEC_TYPE_" + key) for key in (b"DSP", b"HDR_REG", b"MONITOR")]
            == [1, 4, 10], "section_types")
    require(members(0x1B690, 6, 4).get(b"AW_SKT_TYPE_ID") == 1, "sktune_type")
    profiles = members(0x1B750, 6, 4)
    for pid, name in PROFILES.items():
        require(profiles.get(b"AW_PROFILE_" + name.upper().encode()) == pid, "profile_enum")
        # profile_name[pid] has a relocation into .rodata.
        off, info, target = struct.unpack_from("<QQq", data, 0x63450 + 24 * pid)
        require(off == 0x5C0 + 8 * pid and info & 0xFFFFFFFF == 257 and
                0 <= target < 0xA6E8 and data.startswith(name.encode() + b"\0", 0x1A20 + target),
                "profile_relocation")
    require(members(0x100E4, 4, 1024).get(b"volume_desc") == 0x1C4 and
            members(0x10774, 4, 28).get(b"mute_volume") == 16 and
            members(0x1D208, 4, 84).get(b"enable_flag") == 36, "btf_offsets")
    flags = members(0x1D038, 6, 4)
    for i, key in enumerate((b"EN", b"LOGIC", b"IPEAK_EN", b"GAIN_EN",
                             b"VMAX_EN", b"TEMP_EN", b"VOL_EN")):
        require(flags.get(b"MONITOR_" + key + b"_BIT") == i, "monitor_bits")

    def operand(pc, shift=5, mask=65535):
        return (word(data, 0xC108 + pc) >> shift) & mask

    require(operand(0x12FD8) == 0x2113 and operand(0x13284) == 720 and
            operand(0x156D0, 10, 4095) * 4 == 0x1D4, "pid_volume_limit")
    require(operand(0x15720) == 5 and operand(0x15650) == operand(0x15774) == 48 and
            operand(0x15778, 16, 63) == operand(0x1570C, 10, 63) == 6, "volume_pack")
    require(operand(0x13224) == 6025 and operand(0x1322C) == 1023 and
            operand(0x13238) == 0x22, "sensor_scale")
    bits = [operand(pc, 19, 31) for pc in (0x1581C, 0x15824, 0x15828, 0x1582C)]
    require(bits == [14, 11, 3, 1], "irq_bits")
    return dict(chip="2113", profiles=PROFILES, volume_steps_per_coarse=48, mute_steps=720,
                irq_mask=hex(sum(1 << bit for bit in bits)), monitor_header_bytes=84)


def check_dts(data):
    require(b"qupv3_se11_i2c: i2c@88c000 {" in data and
            b"reg = <0x88c000 0x4000>" in data, "amp_bus")
    for ch, (reset, irq, label) in enumerate(((30, 47, "top_left"), (149, 69, "top_right"),
                                              (123, 31, "bottom_right"), (124, 129, "bottom_left"))):
        addr = 0x34 + ch
        nodes = re.findall(rb"aw882xx_smartpa@%x\s*\{([^{}]*)\}" % addr, data)
        require(len(nodes) == 1, "amp_node")
        expected = (b'status = "ok"', b'compatible = "awinic,aw882xx_smartpa"',
                    b'aw-cali-mode = "none"', b"pll-check-disable;", b"sync-load = <0x01>",
                    b"reg = <0x%x>" % addr, b"sound-channel = <0x%02x>" % ch,
                    b"irq-gpio = <0x16b 0x%x 0x2008>" % irq,
                    b"reset-gpio = <0x16b 0x%x 0x00>" % reset,
                    b"pinctrl-0 = <0x%x>" % (0x664 + 2 * ch))
        require(all(value in nodes[0] for value in expected), "amp_wiring")
        pin = b"aw882xx_irq_active_" + label.encode()
        matches = re.findall(re.escape(pin) + rb"\s*\{([^{}]*)mux\s*\{([^{}]*)\}", data)
        require(len(matches) == 1 and b"phandle = <0x%x>" % (0x664 + 2 * ch) in matches[0][0]
                and b'pins = "gpio%d"' % irq in matches[0][1], "amp_irq")
    return dict(bus="0x88c000", channels=4, reset_gpios=[30, 149, 123, 124],
                irq_gpios=[47, 69, 31, 129])


def check_sample(data, profiles):
    prefix, marker, detail = data.partition(b"=== AW_REG_SAMPLE ===")
    require(marker and marker not in detail, "sample_marker")
    rows = re.split(rb"(?m)^=== /sys/bus/i2c/devices/4-00(3[4-7]) ===\s*$", prefix)
    require(len(rows) == 9 and set(rows[1::2]) == {b"34", b"35", b"36", b"37"}, "sample_nodes")
    for row in rows[2::2]:
        require(b"monitor enable: 1" in row and b"reg:0x00=0x2113" in row, "sample_chip")
    pairs = re.findall(rb"(?m)^reg:0x([0-9a-f]{2})=0x([0-9a-f]{4})\r?$", detail)
    live = {int(k, 16): int(v, 16) for k, v in pairs}
    require(len(pairs) == len(live) == 40 and live.get(0) == 0x2113 and
            live.get(4, 0) & 0x4103 == 0x4103 and live.get(5) == 17 and
            not live.get(8, 0x40) & 0x40, "sample_state")
    report = dict(chips=4, snapshot="muted", detailed_registers=len(live))
    if 0x21 in live:
        require(live[0x21] <= 1023, "sample_voltage")
        report.update(voltage_adc=live[0x21], voltage_mv=live[0x21]*6025//1023)
    if profiles is not None:
        matches = []
        for slot, regs in profiles.items():
            common = live.keys() & regs.keys()
            delta = {r: regs[r] ^ live[r] for r in common if regs[r] != live[r]}
            if len(common) == 25 and delta == {4: 0x4103, 8: 0x40}:
                matches.append(slot)
        require(matches == [(0, 0)], "sample_profile")
        report.update(candidate="Music", channel=0, common_registers=25, exact_matches=23)
    return report


def check_android_log(data):
    lines = re.findall(rb"(?m)^\[\s*([0-9]{1,8})\.([0-9]{6})\] \[Awinic\]\[4-00(3[4-7])\]"
                       rb"aw882xx_([^\r\n]+)", data)
    periods, writes, disabled = [], [], []
    for ch in (b"34", b"35", b"36", b"37"):
        times = []
        for sec, sub, address, event in lines:
            if address != ch:
                continue
            if event == b"monitor_get: monitor switch is 1":
                times.append(int(sec)*1000000 + int(sub))
            if event == b"dsp_write_vmax: write vmax done":
                writes.append(ch.decode())
            if event == b"shutdown: stream playback":
                disabled.append(ch)
        require(len(times) == 3 and all(a < b for a, b in zip(times, times[1:])), "monitor_log")
        periods.extend(b-a for a, b in zip(times, times[1:]))
    require(writes == ["35", "36", "37"] and len(disabled) == len(set(disabled)) == 4, "playback_log")
    return dict(monitor_reads=12, period_range_us=[min(periods), max(periods)],
                logged_vmax_writes=writes, shutdown_channels=4, dsp_applied_verified=False)


def check_xnu_log(data):
    rows = re.findall(rb"(?m)adsp: play CoreAudio end ([^\r\n]+)", data)
    require(len(rows) == 17, "xnu_session_count")
    counts, gaps = [], []
    for i, row in enumerate(rows, 1):
        pairs = re.findall(rb"\b([a-z-]+)=(-?[0-9]{1,12})\b", row)
        fields = {key: int(value) for key, value in pairs}
        require(len(pairs) == len(fields) and fields.get(b"starts") == fields.get(b"stops") == i and
                all(fields.get(key) == 0 for key in (b"error", b"status", b"undo", b"zero-pad", b"missing")),
                "xnu_session")
        n = fields.get(b"periods", 0)
        require(n > 0 and fields.get(b"sent") == fields.get(b"done") == n+8 and
                fields.get(b"max-return-us", 0) > 0, "xnu_returns")
        counts.append(n)
        gaps.append(fields[b"max-return-us"])
    require(data.count(b"adsp: play SYSST=311/311/311/311 TEMP=") == len(rows), "xnu_status")
    return dict(historical_sessions=len(rows), periods=sum(counts), returns=sum(counts)+8*len(rows),
                missing=0, largest_return_gap_us=max(gaps), acoustic_quality_measured=False)


def synthetic_acf():
    # Structural test markers only. These are deliberately not functional
    # amp settings, and this buffer cannot pass the stock digest gate.
    data = bytearray(1104)
    struct.pack_into("<I24s", data, 0, 0x0A15F908, b"A2113")
    struct.pack_into("<4I", data, 52, 1024, 16, 80, 1)
    monitor = bytearray(180)
    struct.pack_into("<I8s", monitor, 4, 0x10100, b"AW88261")
    struct.pack_into("<11I", monitor, 28, 1000, 1, 0x5D, 1000, 4, 12, 84, 1000, 4, 12, 132)
    bands = ((4110, 5000, 0), (3910, 4100, 4), (3710, 3900, 8), (0, 3700, 16))
    for i, (lo, hi, gain) in enumerate(bands):
        struct.pack_into("<hh", monitor, 84 + 12 * i, 10 - 5 * i, 12 - 5 * i)
        struct.pack_into("<hhHHI", monitor, 132 + 12 * i, lo, hi, 0, gain, 0)
    index = 0
    for ch in range(4):
        for pid in (6, None, 0, 10):
            if pid is None:
                kind, block = 10, monitor
            else:
                kind, block = 4, bytearray(292)
                struct.pack_into("<8sII", block, 24, b"AW88261", 2, 2)
                struct.pack_into("<I", block, 60, 57)
                markers = {5: {0: 17, 6: 23, 10: 34}[pid], 6: ch, 7: SLOTS[ch] << 8,
                           8: 0 if pid == 10 else ch, 0x54: 0 if pid == 10 else 3 - ch}
                for j, reg in enumerate([*range(3, 59), 0x54]):
                    struct.pack_into("<HH", block, 64 + j * 4, reg, markers.get(reg, 0))
            struct.pack_into("<I", block, 0, sum(block[4:]))
            struct.pack_into("<I16s4H4I", data, 80 + index * 64, 2, b"aw88261", ch, 65535,
                             65535, pid or 0, kind, len(block), len(data), crc8(block))
            index += 1
            data.extend(block)
    return data


def self_test():
    def reject(check, value, expected):
        try:
            check(value)
        except Mismatch as error:
            require(str(error) == expected, "incorrect_rejection")
        else:
            raise Mismatch("missing_rejection")

    acf = synthetic_acf()
    report, profiles = check_acf(acf)
    require(report["register_profiles"] == 12 and report["monitor"]["voltage"] and
            not report["monitor"]["temperature"], "fixture")
    reject(check_acf, acf[:-1], "section_bounds")
    reject(check_acf, acf + b"\0", "trailing_data")
    reject(check_android_log, b"", "monitor_log")
    reject(check_xnu_log, b"", "xnu_session_count")
    for at, reason in ((52, "acf_directory"), (80 + 26, "acf_descriptor"),
                       (80 + 36, "section_bounds"), (1104, "section_crc")):
        acf[at] ^= 1
        reject(check_acf, acf, reason)
        acf[at] ^= 1
    for ch in range(4):
        profiles[ch, 6][5] = 17
    reject(compare_channels, profiles, "profile_delta")
    for ch in range(4):
        profiles[ch, 6][5] = 23
    for pid in (0, 6):
        profiles[1, pid][7] = profiles[0, pid][7]
    reject(compare_channels, profiles, "slot_mapping")
    monitor = acf[0x574:0x628]
    for at, reason in ((36, "monitor_policy"), (44, "monitor_tables"), (68, "monitor_tables"),
                       (132, "voltage_policy")):
        monitor[at] ^= 1
        reject(check_monitor, monitor, reason)
        monitor[at] ^= 1

    body = bytearray(15408)
    struct.pack_into("<I", body, 0x240, 48000)
    body[0x258:0x25F] = b"default"
    for pos in (0x250, 0x274):
        struct.pack_into("<I", body, pos, len(body) - pos - 4)
    for pos, kind, group, index, size in ((0x278, 11, 1, 0, 2356), (0xBC0, 11, 1, 1, 2356),
                                          (0x1508, 4, 2, 0, 4992), (0x289C, 4, 2, 1, 4992)):
        struct.pack_into("<5I", body, pos, kind, group, index, 0, size)
    body[0x2E50], body[0x2F38] = 1, 2
    check_tune_body(body)
    for pos, reason in ((0x250, "sktune_length"), (0xBB0, "sktune_pair_delta"),
                        (0x289C, "sktune_record"), (0x2E50, "sktune_pair_delta")):
        body[pos] ^= 1
        reject(check_tune_body, body, reason)
        body[pos] ^= 1
    reject(check_dts, b"aw882xx_smartpa@34", "amp_bus")
    reject(lambda d: check_sample(d, None), b"monitor enable: 1", "sample_marker")


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--self-test", action="store_true", help="synthetic in-memory cases")
    roles = {"acf": "aw882xx_acf.bin", "driver": "aw882xx_dlkm.ko", "dts": "live-fdt.dts",
             "sample": "aw882xx_live.txt", "acdb": "Forte_acdb_cal.acdb",
             "android_log": "android-z64/audio/summary.txt", "xnu_log": "audio-mic-interactive-xnu.log"}
    for role, name in roles.items():
        parser.add_argument("--" + role.replace("_", "-"), metavar="FILE", help=name)
    args = parser.parse_args()
    if not args.self_test and not any(getattr(args, role) for role in roles):
        parser.error("pass --self-test or a local input")
    result, profiles = {}, None
    checks = {"driver": check_driver, "dts": check_dts, "acdb": check_acdb,
              "android_log": check_android_log, "xnu_log": check_xnu_log}
    role = "self_test"
    try:
        if args.self_test:
            self_test()
            result[role] = "passed"
        for role in roles:
            path = getattr(args, role)
            if path is None:
                continue
            data = read_input(role, path)
            if role == "acf":
                result[role], profiles = check_acf(data)
            elif role == "sample":
                result[role] = check_sample(data, profiles)
            else:
                result[role] = checks[role](data)
    except (Mismatch, OSError) as error:
        reason = str(error) if isinstance(error, Mismatch) else "read_error"
        print(json.dumps({"role": role, "rejected": reason}), file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
