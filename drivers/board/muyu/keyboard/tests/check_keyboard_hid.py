#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline O81 HID layout checks. --android expects android-z63/input/getevent_and_devices.txt.

No device access or toolchain required. This checks semantics, not file identity.
The separate firmware check validates the MCU transfer-width table.
"""

import argparse
import json
import os
import re
import stat
import struct
import sys

# Top-level Usage Page, Usage, report ID, complete HID Input bytes, Android product.
PROFILES = {
    "Keyboard": (1, 6, 5, 9, 0xa3),
    "Mouse": (1, 2, 2, 8, 0xa2),
    "Consumer": (12, 1, 6, 3, 0xa4),
    "Touch": (13, 5, 25, 21, 0xa1),
}
SYMBOLS = {f"HID_{kind}ReportDescriptor".encode(): kind for kind in PROFILES}
HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
SECTION = struct.Struct("<IIQQQQIIQQ")
SYMBOL = struct.Struct("<IBBHQQ")
LIMIT = 8 << 20


class Mismatch(ValueError):
    """A fixed diagnostic without any user file contents or filenames."""


def require(ok, reason):
    if not ok:
        raise Mismatch(reason)


def read_file(path):
    before = os.lstat(path)
    require(stat.S_ISREG(before.st_mode) and 0 < before.st_size <= LIMIT, "input_file")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as f:
        current = os.fstat(fd)
        require(stat.S_ISREG(current.st_mode) and os.path.samestat(before, current), "input_changed")
        data = f.read(before.st_size + 1)
        after = os.fstat(fd)
        require(before.st_size == len(data) == after.st_size and before.st_mtime_ns == after.st_mtime_ns,
                "input_changed")
    return data


EDGE_SYMBOLS = {b"param_list": "names", b"param_list_string_count": "count"}


def descriptors(elf, edge=False):
    """Locate section-relative STT_OBJECT symbols in a little-endian AArch64 .ko."""
    require(len(elf) >= HEADER.size, "elf_header")
    h = HEADER.unpack_from(elf)
    require(h[0][:7] == b"\x7fELF\x02\x01\x01" and h[1:4] == (1, 183, 1) and
            h[8] == HEADER.size and h[11] == SECTION.size, "elf_header")
    start, count = h[6], h[12]
    require(1 <= count <= 2048 and HEADER.size <= start <= len(elf) - count * SECTION.size, "elf_sections")
    sections = [SECTION.unpack_from(elf, start + i * SECTION.size) for i in range(count)]

    def region(idx, kind):
        require(0 < idx < count, "elf_index")
        entry = sections[idx]
        off, size = entry[4:6]
        require(entry[1] == kind and HEADER.size <= off <= len(elf) - size, "elf_bounds")
        return memoryview(elf)[off:off+size]

    tables = [i for i, s in enumerate(sections) if s[1] == 2]
    require(len(tables) == 1, "elf_symtab")
    idx = tables[0]
    symbols = region(idx, 2)
    names = bytes(region(sections[idx][6], 3))
    require(sections[idx][9] == SYMBOL.size and len(symbols) % SYMBOL.size == 0 and
            len(symbols) <= 65536 * SYMBOL.size and names[:1] == b"\0", "elf_symbols")
    wanted = EDGE_SYMBOLS if edge else SYMBOLS
    reports = {}
    for key, info, _, sec, value, size in SYMBOL.iter_unpack(symbols):
        require(key < len(names), "elf_string")
        end = names.find(b"\0", key, key+64)
        kind = wanted.get(names[key:end]) if end >= 0 else None
        if kind is None:
            continue
        require(kind not in reports and info & 15 == 1, "elf_object")
        body = region(sec, 1)
        require(sections[sec][2] & 2 and not sections[sec][2] & 4 and
                0 < size <= 2048 and value <= len(body) - size, "elf_descriptor")
        reports[kind] = bytes(body[value:value+size])
    require(set(reports) == set(wanted.values()), "missing_descriptor")
    if edge:
        section_names = bytes(region(h[13], 3))
        indices = [i for i, s in enumerate(sections) if section_names[s[0]:s[0]+5] == b".BTF\0"]
        require(len(indices) == 1, "elf_btf_section")
        reports["btf"] = bytes(region(indices[0], 1))
    return reports


def report_layout(kind, descriptor):
    """Interpret short items using separate Input, Output and Feature bit offsets."""
    app_page, app_usage, report_id, size = PROFILES[kind][:4]
    fields = {"in": [], "out": [], "feature": []}
    offsets = dict.fromkeys(fields, 0)
    globals_ = {}
    usages, bounds, stack, collections = [], {}, [], []
    pos = depth = ids = 0
    while pos < len(descriptor):
        prefix = descriptor[pos]
        pos += 1
        n = (0, 1, 2, 4)[prefix & 3]
        tag = prefix & 0xfc
        require(prefix != 0xfe and pos+n <= len(descriptor), "hid_item")
        raw = descriptor[pos:pos+n]
        pos += n
        value = int.from_bytes(raw, "little")
        if tag in (0xa4, 0xb4):
            require(not n, "hid_stack")
            if tag == 0xa4:
                stack.append(globals_.copy())
            else:
                require(stack, "hid_stack")
                globals_ = stack.pop()
            continue
        if tag in (4, 0x14, 0x24, 0x34, 0x44, 0x54, 0x64, 0x74, 0x84, 0x94):
            require(n, "hid_global")
            if tag in (0x14, 0x34) or (tag in (0x24, 0x44) and globals_.get(tag-16, 0) < 0):
                value = int.from_bytes(raw, "little", signed=True)
            if tag == 0x84:
                require(n == 1 and value == report_id and not ids, "hid_id")
                ids += 1
            globals_[tag] = value
            continue
        if tag in (8, 0x18, 0x28):
            require(n in (1, 2), "hid_usage")
            if tag == 8:
                usages.append(value)
            else:
                require(tag not in bounds, "hid_usage")
                bounds[tag] = value
            continue

        page = globals_.get(4)
        if tag == 0xa0:
            require(n == 1 and depth <= 1 and not bounds, "hid_collection")
            if not depth:
                require(not collections and value == 1 and
                        (page, usages) == (app_page, [app_usage]), "hid_application")
            collections.append(value)
            depth += 1
        elif tag == 0xc0:
            require(not n and depth, "hid_collection")
            depth -= 1
        else:
            channel = {0x80: "in", 0x90: "out", 0xb0: "feature"}.get(tag)
            require(channel and n and depth and globals_.get(0x84) == report_id, "hid_main")
            bits, count = globals_.get(0x74, 0), globals_.get(0x94, 0)
            require(0 < bits <= 32 and 0 < count <= 256, "hid_width")
            start = offsets[channel]
            offsets[channel] += count * bits
            require(offsets[channel] <= 4096, "hid_length")
            if not value & 1:  # Skip constant padding but preserve its offset.
                if bounds:
                    require(not usages and bounds.keys() == {0x18, 0x28}, "hid_range")
                    use = (bounds[0x18], bounds[0x28])
                    if value & 2:
                        require(use[1]-use[0]+1 == count, "hid_range")
                        use = tuple(range(use[0], use[1]+1))
                else:
                    require(usages and value & 2, "hid_usage")
                    use = tuple(usages)
                physical = None
                logical = (globals_.get(0x14), globals_.get(0x24))
                if kind == "Touch" and page == 1:
                    physical = tuple(globals_.get(k) for k in (0x34, 0x44, 0x54, 0x64))
                if kind == "Touch" and page == 13 and use == (0x51,):
                    # The ID inherits an unrelated logical range. It is an
                    # opaque eight-bit identifier, not a direct slot index.
                    logical = None
                fields[channel].append((start, bits, count, value, page, use, logical, physical))
        usages, bounds = [], {}

    children = {"Touch": [2]*3, "Mouse": [0]}.get(kind, [])
    require(not depth and not stack and not usages and not bounds and
            collections == [1] + children and ids == 1, "hid_nesting")
    require(offsets == {"in": (size-1)*8, "out": 8 if kind == "Keyboard" else 0,
                        "feature": 2056 if kind == "Touch" else 0}, "hid_lengths")
    return fields


def check_driver(data):
    raw = descriptors(data)
    layouts = {name: report_layout(name, descriptor) for name, descriptor in raw.items()}
    binary = (0, 1)
    require(layouts["Keyboard"]["in"] == [
        (0, 1, 8, 2, 7, tuple(range(224, 232)), binary, None),
        (16, 8, 6, 0, 7, (0, 164), (0, 164), None)], "keyboard_input")
    require(layouts["Keyboard"]["out"] == [
        (0, 1, 5, 2, 8, (1, 2, 3, 4, 5), binary, None)], "keyboard_led")
    require(layouts["Mouse"]["in"] == [
        (0, 1, 5, 2, 9, (1, 2, 3, 4, 5), binary, None),
        (8, 16, 3, 6, 1, (48, 49, 56), (-32768, 32767), None)], "mouse_input")
    require(layouts["Consumer"]["in"] == [
        (0, 16, 1, 0, 12, (0, 896), (0, 896), None)], "consumer_input")
    touch = [(0, 1, 2, 2, 9, (1, 2), binary, None)]
    for base in (8, 56, 104):
        for index, flag in enumerate((0x42, 0x32, 0x47)):
            touch.append((base+index, 1, 1, 2, 13, (flag,), binary, None))
        touch.append((base+8, 8, 1, 2, 13, (0x51,), None, None))
        touch.append((base+16, 16, 1, 2, 1, (48,), (0, 3199), (0, 94, 15, 17)))
        touch.append((base+32, 16, 1, 2, 1, (49,), (0, 2135), (0, 42, 15, 17)))
    touch.append((152, 8, 1, 2, 13, (0x54,), (0, 8), None))
    require(layouts["Touch"]["in"] == touch, "touch_input")
    require(layouts["Touch"]["feature"] == [
        (0, 8, 1, 2, 13, (0x55,), (0, 8), None),
        (8, 8, 256, 2, 0xff00, (0xc5,), (0, 255), None)], "touch_feature")
    return {"descriptors": len(raw), "hid_input_bytes": {k: v[3] for k, v in PROFILES.items()},
            "button_bits": 5, "wheel_signed_bits": 16, "touch_slots": 3,
            "contact_stride": 6, "count_offset": 20, "consumer_usage_bits": 16}


EDGES = {
    "edge-area-left-min": 0, "edge-area-left-max": 320,
    "edge-area-right-min": 2879, "edge-area-right-max": 3199,
    "edge-area-top-min": 0, "edge-area-top-max": 427,
    "edge-area-bottom-min": 1708, "edge-area-bottom-max": 2135,
    "shield-frame-count-limit": 140, "one-swipe-dis-limit": 40000,
    "two-swipe-dis-limit": 2500, "two-pinch-dis-limit": 2500,
    "three-swipe-dis-limit": 10000, "two-fingers-gesture-dis": 925444,
}


def btf_layout(blob):
    """Resolve the local split-BTF strings and linked contact types without vmlinux."""
    require(len(blob) >= 24, "btf_header")
    magic, version, flags, header, start, length, offset, size = struct.unpack_from("<HBBIIIII", blob)
    require((magic, version, flags) == (0xeb9f, 1, 0) and header >= 24 and
            start + length <= offset and header + offset + size <= len(blob), "btf_header")
    strings = blob[header+offset:header+offset+size]
    pos, end = header + start, header + start + length
    types = []
    while pos < end:
        require(end-pos >= 12 and len(types) < 65536, "btf_type")
        name, info, value = struct.unpack_from("<III", blob, pos)
        pos += 12
        kind, n, flag = (info >> 24) & 31, info & 65535, info >> 31
        require(1 <= kind <= 19 and not (info & 0x60ff0000), "btf_kind")
        # Type-specific suffixes. Functions use vlen for linkage.
        extra = {1: 4, 3: 12, 4: 12*n, 5: 12*n, 6: 8*n, 13: 8*n, 14: 4,
                 15: 12*n, 17: 4, 19: 12*n}.get(kind, 0)
        require(pos + extra <= end, "btf_type")
        types.append((name, kind, value, flag, blob[pos:pos+extra]))
        pos += extra

    # In split BTF both indices are relative to an external base. Anchor
    # names via the unique six-byte raw contact, then ID references via
    # touchpad_slot.first_edge_point. Verify all subsequent links separately.
    anchor = b"touchpad_point_hid_raw\0"
    candidates = [i for i, t in enumerate(types) if t[1:4] == (4, 6, 1) and len(t[4]) == 72]
    require(len(candidates) == 1 and strings.count(anchor) == 1, "btf_anchor")
    contact = candidates[0]
    bias = types[contact][0] - strings.index(anchor)
    require(bias >= 0, "btf_strings")

    def label(key):
        if not key or key < bias:
            return ""  # anonymous or inherited from the unavailable base
        at = key - bias
        stop = strings.find(b"\0", at, at+256)
        require(stop >= 0, "btf_strings")
        return strings[at:stop].decode("ascii")

    def named(name, kind):
        matches = [i for i, t in enumerate(types) if t[1] == kind and label(t[0]) == name]
        require(len(matches) == 1, "btf_named_type")
        return matches[0]

    def members(index, width, kind=4):
        _, actual, length, bitfields, body = types[index]
        require(actual == kind and length == width, "btf_structure")
        return [(label(k), offset & 0xffffff if bitfields else offset,
                 offset >> 24 if bitfields else 0, ref)
                for k, ref, offset in struct.iter_unpack("<III", body)]

    point = members(contact, 6)
    require([x[:3] for x in point] == [
        ("tip_switch", 0, 1), ("in_range", 1, 1), ("touch_valid", 2, 1),
        ("contact_identifier", 8, 0), ("pos_x", 16, 0), ("pos_y", 32, 0)], "btf_contact")
    slot = named("touchpad_slot", 4)
    fields = members(slot, 40)
    require(len(fields) == 7 and fields[5][1:3] == (208, 0) and
            fields[6][:3] == ("first_edge_point", 256, 0) and fields[5][3] == fields[6][3], "btf_slot")
    first = fields[6][3] - contact
    require(first > 0, "btf_type_base")

    def local(ref):
        require(first <= ref < first + len(types), "btf_link")
        return ref - first

    def array(ref, element, count):
        t = types[local(ref)]
        require(t[1] == 3 and t[2] == 0, "btf_array")
        elem, _, n = struct.unpack("<III", t[4])
        require(elem == element and n == count, "btf_array")

    union = members(named("touchpad_report_hid_raw", 5), 22, 5)
    require(len(union) == 2 and all(x[1] == 0 for x in union), "btf_union")
    report = members(local(union[0][3]), 22)
    require(len(report) == 5 and report[0][1] == 0 and [x[:3] for x in report[1:]] == [
        ("button_1", 8, 1), ("button_2", 9, 1), ("point_hid_raw", 16, 0),
        ("contact_count", 160, 0)], "btf_report")
    require(point[3][3] == report[0][3] == report[4][3] and point[4][3] == point[5][3], "btf_scalars")
    array(report[3][3], first + contact, 3)
    array(union[1][3], report[0][3], 22)  # padded C container, not the 21-byte HID transfer
    param = named("touchpad_edge_filter_param", 4)
    fields = members(param, 4 * len(EDGES))
    require([x[:3] for x in fields] == [(k.replace("-", "_"), 32*i, 0) for i, k in enumerate(EDGES)]
            and len({x[3] for x in fields}) == 1, "btf_parameters")
    pdata = named("xiaomi_touchpad_pdata", 4)
    state = members(pdata, types[pdata][2])
    slot_arrays = [ref for _, bit, _, ref in state if bit == 72*8]
    require(len(slot_arrays) == 1 and ("edge_filter_param", 240*8, 0, first + param) in state and
            any(x[:3] == ("edge_filter_enable", 64*8, 0) for x in state), "btf_state")
    array(slot_arrays[0], first + slot, 3)
    for fn in ("xiaomi_touchpad_edge_filter", "xiaomi_touchpad_edge_filter_param_init"):
        named(fn, 12)


def check_edge_driver(data):
    obj = descriptors(data, edge=True)
    btf_layout(obj["btf"])
    require(obj["count"] == struct.pack("<I", len(EDGES)) and
            len(obj["names"]) == 128*len(EDGES), "edge_table_size")
    for i, key in enumerate(EDGES):
        entry = obj["names"][128*i:128*(i+1)]
        require(entry.split(b"\0", 1)[0] == ("touchpad," + key).encode(), "edge_table_name")
    return {"contact_bytes": 6, "report_slots": 3, "count_offset": 20,
            "c_container_bytes": 22, "filter_parameters": len(EDGES)}


def check_dts(data):
    # The text form emitted by dtc. Scope the comparison to the controller.
    nodes = re.findall(r"\bnanosic@4c\s*\{([^{}]*)\}\s*;", data.decode("utf-8"))
    require(len(nodes) == 1, "dts_node")
    node = nodes[0]
    require(re.search(r'\bcompatible\s*=\s*"nanosic,803"\s*;', node) and
            re.search(r"\breg\s*=\s*<\s*0x4c\s*>\s*;", node) and
            not re.search(r'\bstatus\s*=\s*"disabled"', node), "dts_controller")
    props = re.findall(r"touchpad,([\w-]+)\s*=\s*<\s*(0x[\da-fA-F]+|\d+)\s*>\s*;", node)
    require(len(props) == len(EDGES) and {k: int(v, 0) for k, v in props} == EDGES, "dts_geometry")
    return {"properties": len(props), "edge_shield_frames": EDGES["shield-frame-count-limit"]}


AXES = {"ABS_X": (3199, 34), "ABS_Y": (2135, 51), "ABS_MT_SLOT": (7, 0),
        "ABS_MT_POSITION_X": (3199, 34), "ABS_MT_POSITION_Y": (2135, 51),
        "ABS_MT_DISTANCE": (1, 0)}
CAPS = {"Keyboard": {"KEY_CAPSLOCK", "KEY_LEFTCTRL", "KEY_RIGHTSHIFT"},
        "Mouse": {"BTN_MOUSE", "BTN_RIGHT", "BTN_MIDDLE", "BTN_SIDE", "BTN_EXTRA",
                  "REL_X", "REL_Y", "REL_WHEEL"},
        "Touch": {"BTN_TOUCH", "BTN_TOOL_TRIPLETAP", "INPUT_PROP_POINTER"},
        "Consumer": {"ABS_VOLUME"}}


def check_android(data):
    text = data.decode("utf-8")
    records = re.findall(r'(?m)^I: Bus=0006 Vendor=15d9 Product=([0-9a-f]{4}) Version=[0-9a-f]{4}\r?\n'
                         r'N: Name="Xiaomi (\w+)"', text)
    groups = re.split(r'(?m)^[ \t]*name:\s*"([^"\r\n]+)"[ \t]*\r?$', text)
    sections = {}
    for name, body in zip(groups[1::2], groups[2::2]):
        if name.startswith("Xiaomi ") and name[7:] in PROFILES:
            require(name[7:] not in sections, "android_duplicate")
            sections[name[7:]] = body
    for kind, (_, _, _, _, product) in PROFILES.items():
        require(records.count((f"{product:04x}", kind)) == 1 and kind in sections, "android_device")
        require(CAPS[kind] <= set(re.findall(r"\b[A-Z][A-Z0-9_]+\b", sections[kind])), "android_capability")
    for axis, (limit, resolution) in dict(AXES, ABS_VOLUME=(896, 0)).items():
        body = sections["Consumer" if axis == "ABS_VOLUME" else "Touch"]
        fields = re.findall(rf"\b{axis}[ \t]*: value -?\d+, min 0, max (\d+), "
                            r"fuzz 0, flat 0, resolution (\d+)\b", body)
        require(fields == [(str(limit), str(resolution))], "android_axis")
    return {"devices": len(PROFILES), "mt_slots_advertised": 8, "resolution": [34, 51]}


def synthetic_report(kind):
    """Construct equivalent test items from field types, using wide encodings."""
    buf = bytearray()

    def item(tag, *values):
        for v in values:
            buf.extend(struct.pack("<BH", tag | 2, v & 65535))

    def field(page, usage, bits, count, flags=2, maximum=1, main=0x80, minimum=0):
        if usage:
            item(4, page)
            if flags & 2:
                item(8, *usage)
            else:
                item(0x18, usage[0])
                item(0x28, usage[1])
        item(0x14, minimum)
        item(0x24, maximum)
        item(0x74, bits)
        item(0x94, count)
        item(main, flags)

    page, usage, rid = PROFILES[kind][:3]
    item(4, page)
    item(8, usage)
    buf.extend((0xa1, 1, 0x85, rid))
    if kind == "Keyboard":
        field(7, range(224, 232), 1, 8)
        field(0, (), 8, 1, 1)
        field(7, (0, 164), 8, 6, 0, 164)
        field(8, range(1, 6), 1, 5, main=0x90)
        field(0, (), 3, 1, 1, main=0x90)
    elif kind == "Consumer":
        field(12, (0, 896), 16, 1, 0, 896)
    elif kind == "Mouse":
        buf.extend((0xa1, 0))
        field(9, range(1, 6), 1, 5)
        field(0, (), 1, 3, 1)
        field(1, (48, 49, 56), 16, 3, 6, 32767, minimum=-32768)
        buf.append(0xc0)
    else:
        field(9, (1, 2), 1, 2)
        field(0, (), 6, 1, 1)
        for _ in range(3):
            buf.extend((0xa1, 2))
            for bit in (0x42, 0x32, 0x47):
                field(13, (bit,), 1, 1)
            field(0, (), 5, 1, 1)
            field(13, (0x51,), 8, 1, maximum=255)
            item(0x34, 0)
            item(0x54, 15)
            item(0x64, 17)
            for axis, logical, physical in ((48, 3199, 94), (49, 2135, 42)):
                item(0x44, physical)
                field(1, (axis,), 16, 1, maximum=logical)
            buf.append(0xc0)
        field(13, (0x54,), 8, 1, maximum=8)
        field(13, (0x55,), 8, 1, maximum=8, main=0xb0)
        field(0xff00, (0xc5,), 8, 256, maximum=255, main=0xb0)
    buf.append(0xc0)
    return bytes(buf)


def synthetic_btf(fault=""):
    # Small linked type graph with deliberately different type and string
    # bases from the real split BTF. No machine instructions or device data.
    names, types = bytearray(), bytearray()
    first = 9000

    def index(name):
        if not name:
            return 0
        value = 7000 + len(names)
        names.extend(name.encode() + b"\0")
        return value

    def record(name, kind, size, fields=()):
        info = kind << 24
        raw = bytearray()
        if kind == 3:
            raw.extend(struct.pack("<III", fields[0], 8, fields[1]))
        else:
            info |= len(fields)
            if any(width for _, _, _, width in fields):
                info |= 1 << 31
            for label, ref, off, width in fields:
                raw.extend(struct.pack("<III", index(label), ref, off | (width << 24)))
        types.extend(struct.pack("<III", index(name), info, size) + raw)

    record("touchpad_point_hid_raw", 4, 6, [
        ("tip_switch", 1, 0, 1), ("in_range", 1, 1, 1), ("touch_valid", 1, 2, 1),
        ("contact_identifier", 2, 8, 0), ("pos_x", 3, 16, 0), ("pos_y", 3, 33 if fault == "y" else 32, 0)])
    record("touchpad_slot", 4, 40, [("", 8, pos, 0) for pos in (0, 64, 128, 160, 192)] +
           [("", first, 208, 0), ("first_edge_point", first, 256, 0)])
    record("", 3, 0, (first, 4 if fault == "slots" else 3))
    record("", 4, 22, [("", 2, 0, 0), ("button_1", 1, 8, 1), ("button_2", 1, 9, 1),
           ("point_hid_raw", first+2, 16, 0), ("contact_count", 2, 168 if fault == "count" else 160, 0)])
    record("", 3, 0, (2, 22))
    record("touchpad_report_hid_raw", 5, 22, [("", first+3, 0, 0), ("", first+4, 0, 0)])
    record("touchpad_edge_filter_param", 4, 56, [
        (k.replace("-", "_"), 8, i*32, 0) for i, k in enumerate(EDGES)])
    record("", 3, 0, (first+1, 3))
    record("xiaomi_touchpad_pdata", 4, 296, [
        ("edge_filter_enable", 1, 512, 0), ("", first+7, 576, 0),
        ("edge_filter_param", first+(5 if fault == "link" else 6), 1920, 0)])
    record("xiaomi_touchpad_edge_filter", 12, 7)
    record("xiaomi_touchpad_edge_filter_param_init", 12, 7)
    return struct.pack("<HBBIIIII", 0xeb9f, 1, 0, 24, 0, len(types), len(types), len(names)) + types + names


def synthetic_elf(reports, btf=None):
    # An in-memory ET_REL fixture with no executable section or vendor material.
    names, body, symbols = bytearray(1), bytearray(17), bytearray(SYMBOL.size)
    table = EDGE_SYMBOLS if btf is not None else SYMBOLS
    for symbol, kind in reversed(list(table.items())):
        report = reports[kind]
        symbols += SYMBOL.pack(len(names), 1, 0, 1, len(body), len(report))
        names += symbol + b"\0"
        body += report
    btf_name = len(names)
    if btf is not None:
        names += b".BTF\0"
    data = bytearray(HEADER.size)
    sections = bytearray(SECTION.size)
    for t, region, link, entry in ((1, body, 0, 0), (3, names, 0, 0), (2, symbols, 2, SYMBOL.size)):
        sections += SECTION.pack(0, t, 2 if t == 1 else 0, 0, len(data), len(region), link, 0, 1, entry)
        data += region
    if btf is not None:
        sections += SECTION.pack(btf_name, 1, 0, 0, len(data), len(btf), 0, 0, 1, 0)
        data += btf
    HEADER.pack_into(data, 0, b"\x7fELF\x02\x01\x01", 1, 183, 1, 0, 0, len(data), 0,
                     HEADER.size, 0, 0, SECTION.size, len(sections)//SECTION.size, 2 if btf is not None else 0)
    return data + sections


def self_test():
    def reject(fn, fixture):
        try:
            fn(fixture)
        except Mismatch:
            return
        raise Mismatch("self_test_missed_rejection")

    raw = {kind: synthetic_report(kind) for kind in PROFILES}
    elf = synthetic_elf(raw)
    check_driver(elf)
    reject(check_driver, elf[:-1])
    reject(check_driver, elf.replace(b"HID_Mouse", b"HID_Touch"))
    for kind, desc in raw.items():
        reject(check_driver, synthetic_elf(dict(raw, **{kind: desc[:-1]})))
        bad = bytearray(desc)
        bad[9] ^= 1  # wrong report ID in the generated fixture
        reject(check_driver, synthetic_elf(dict(raw, **{kind: bad})))
    for kind, tag, old, new in (("Mouse", 8, 56, 48), ("Consumer", 0x24, 896, 895),
                                ("Touch", 0x44, 42, 55), ("Keyboard", 0x94, 6, 5)):
        before, after = (struct.pack("<BH", tag | 2, x) for x in (old, new))
        reject(check_driver, synthetic_elf(dict(raw, **{kind: raw[kind].replace(before, after, 1)})))

    params = b"".join(("touchpad," + k).encode().ljust(128, b"\0") for k in EDGES)
    obj = {"names": params, "count": struct.pack("<I", len(EDGES))}
    btf = synthetic_btf()
    edge = synthetic_elf(obj, btf)
    check_edge_driver(edge)
    for fault in ("y", "slots", "count", "link"):
        reject(check_edge_driver, synthetic_elf(obj, synthetic_btf(fault)))
    reject(check_edge_driver, synthetic_elf(obj, btf[:-1]))
    reject(check_edge_driver, edge.replace(b".BTF\0", b".XXX\0"))
    reject(check_edge_driver, edge.replace(b"one_swipe_dis_limit", b"one_swipe_dis_other"))
    reject(check_edge_driver, edge.replace(b"edge-area-left-min", b"edge-area-left-bad"))
    reject(check_edge_driver, synthetic_elf(dict(obj, count=struct.pack("<I", 13)), btf))

    dts = ('nanosic@4c { compatible = "nanosic,803"; reg = <0x4c>;\n' +
           "".join(f"touchpad,{k} = <{v}>;\n" for k, v in EDGES.items()) + "};").encode()
    check_dts(dts)
    reject(check_dts, dts.replace(b"<140>", b"<141>"))
    android = ""
    for kind, caps in CAPS.items():
        android += f'name: "Xiaomi {kind}"\n' + " ".join(sorted(caps)) + "\n"
        axes = AXES if kind == "Touch" else {"ABS_VOLUME": (896, 0)} if kind == "Consumer" else {}
        for key, (maximum, res) in axes.items():
            android += f"{key}: value 0, min 0, max {maximum}, fuzz 0, flat 0, resolution {res}\n"
        android += f'I: Bus=0006 Vendor=15d9 Product={PROFILES[kind][4]:04x} Version=0000\nN: Name="Xiaomi {kind}"\n'
    check_android(android.encode())
    reject(check_android, android.replace("max 3199", "max 3200").encode())
    reject(check_android, android.replace("REL_WHEEL", "NO_WHEEL").encode())
    return "passed"


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Mismatch("arguments")


def main():
    parser = Parser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--driver", help="nanosic_driver.ko from the stock vendor_dlkm image")
    parser.add_argument("--edge-driver", help="xiaomi_keyboard_driver.ko with local .BTF types")
    parser.add_argument("--dts", help="saved O81 live-fdt.dts")
    parser.add_argument("--android", help="saved android-z63/input/getevent_and_devices.txt")
    args = parser.parse_args()
    result = {}
    if args.self_test:
        result["synthetic"] = self_test()
    for key, check in (("driver", check_driver), ("edge_driver", check_edge_driver),
                       ("dts", check_dts), ("android", check_android)):
        if path := getattr(args, key):
            result[key] = check(read_file(path))
    require(result, "explicit_input_required")
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except Mismatch as error:
        sys.exit("Keyboard HID check failed, " + str(error))
    except (OSError, ValueError, struct.error):
        sys.exit("Keyboard HID check failed, unreadable input")
