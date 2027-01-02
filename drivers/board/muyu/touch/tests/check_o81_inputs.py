#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only checks for explicitly supplied MUYU OS4.0.4.0 O81 CSOT inputs."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys


# File identity pins the static analysis to one release. No raw input is logged.
DIGESTS = {
    "firmware": "6dde16893dfde1677f5321d39e65ecc66efe10c9eaa0f2e14afd29e346334ab1",
    "ini": "015ec1fd06b6a0243a6cc41f587150f6fe8421316b51ab082410a7eb0d1e159d",
    "nt_ko": "294a622683d15f7840f2431ac96df02a52625c1e109f2b6f8fea119f43f83a62",
    "xiaomi_ko": "ec9e8ed6d71bf33abb671ec53c7ec7f1e34eee138534fe28569e1b9e3bb9ef4b",
    "service": "80f2d0431bc68fb3195620c8f22ec173c8f66100ec84f613301dc41f4efc1d6f",
    "touch_lib": "33ab57d793f67983853b2119fed79acbf24a4862169fb757290ca8353ff988aa",
    "bt_lib": "b507aab32133057b23eccc92dde0e5f92805a650c3aec855b7ce306db579f213",
}
BUILD_IDS = {
    "nt_ko": "67762ddb97a8e060736632907374b6fe94e0369b",
    "xiaomi_ko": "71d1f562e61741e3e902910ab7c88946fe5f537b",
    "service": "b577b9f4600434750c87262542f2d8e3",
    "touch_lib": "df97d31ae361b767b788a679a4b062182a3afe55",
    "bt_lib": "5a0b3529dcc6c389fef7a369a07b86f3",
}
LIMIT = 20 * 1024 * 1024
CONFIG = {
    "project_infor": dict(ini_file_version=(2026, 10, 19, 1), project_vendor_id=81,
                          frame_data_type=3, use_diff_frame=0, super_resolution=10),
    "hw": dict(hal_row_num=40, hal_col_num=60, hal_node_num=2400, hal_snode_num=100,
               hal_nnode_num=240, display_x_resolution=2136, display_y_resolution=3200,
               x_flip=0, y_flip=0, xy_flip=0),
    "stylus": dict(stylus_en=1, stylus_num_col1=12, stylus_num_row1=40,
                   stylus_num_col2=60, stylus_num_row2=8,
                   stylus_up_threshold=200, stylus_hover_threshold=1500,
                   stylus_ring_threshold=200, stylus_tilt_factor=1500,
                   stylus_tip_slope_tx=6, stylus_tip_slope_rx=6,
                   stylus_2_tip_slope_tx=7, stylus_2_tip_slope_rx=7,
                   stylus_ring_slope_tx=10, stylus_ring_slope_rx=10,
                   stylus_rx_l_edge_param=8, stylus_rx_r_edge_param=8,
                   stylus_tx_l_edge_param=8, stylus_tx_r_edge_param=8,
                   stylus_tilt_calibration_en=1,
                   stylus_tilt_calibration_thd=45, stylus_tilt_calibration_rate=10,
                   stylus_2_tilt_calibration_thd=24, stylus_2_tilt_calibration_rate=7,
                   stylus_angle=(0, 1500, 3000, 4500, 6000, 7000),
                   stylus_coor_diff=(0, 45, 74, 96, 114, 126),
                   stylus_2_coor_diff=(0, 24, 42, 56, 66, 75),
                   stylus_freq_tx1=(28571, 23529, 40000, 20000),
                   stylus_freq_tx2=(17391, 14285, 11428, 8695)),
}


class Mismatch(ValueError):
    """A constant diagnostic code with no data from the supplied file."""


def require(ok, reason):
    if not ok:
        raise Mismatch(reason)


def read_file(path):
    # Check before opening, so a FIFO or character device is never an input.
    info = os.lstat(path)
    require(stat.S_ISREG(info.st_mode) and 0 < info.st_size <= LIMIT, "not_regular_or_size")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as source:
        current = os.fstat(fd)
        require(stat.S_ISREG(current.st_mode) and os.path.samestat(info, current), "changed")
        data = source.read(LIMIT + 1)
        require(len(data) == info.st_size, "changed")
        return data


def check_firmware(data):
    require(len(data) == 0x3C000 and data[-3:] == b"NVT", "firmware_extent")
    require(struct.unpack_from("<III", data) == (0x200, 0, 0x174D7), "ilm_header")
    off, dst, last = struct.unpack_from("<III", data, 12)
    require((off, dst, last) == (0x22000, 0x100000, 0x1409F), "dlm_header")
    # The poll record lies within the DLM section. Kernel CTP_SPI_READ includes
    # an extra leading byte while these file offsets address actual chip data.
    poll = off + (0x1093D8 - dst)
    require(off <= poll and poll + 39 <= off + last + 1 <= len(data), "dlm_bounds")
    length, version = struct.unpack_from("<HH", data, poll + 2)
    require((length, version) == (5176, 0x11), "poll_length_version")
    require(tuple(data[poll+14:poll+16]) == (60, 40), "poll_grid")
    require(struct.unpack_from("<HH", data, poll + 20) == (2136, 3200), "poll_display")
    require(struct.unpack_from("<BHHH", data, poll + 32) == (3, 4800, 0, 0), "poll_type")
    require(tuple(data[0x3B000:0x3B004]) == (version, version ^ 255, 60, 40), "fw_info")
    require(struct.unpack_from("<H", data, 0x3B022)[0] == 0x598F, "panel_pid")
    return dict(panel="CSOT", pid="598f", version="11", poll_bytes=39,
                payload_bytes=length, frame_with_offset=257 + length, frame_data_type=3)


def numbers(text, pattern, size):
    # Deliberately recognize only the checked-in integer array declarations.
    matches = re.findall(pattern, text)
    require(len(matches) == 1, "array_definition")
    items = matches[0].strip().split(",")
    if items[-1] == "":
        items.pop()
    require(len(items) == size and all(re.fullmatch(r"0|[1-9][0-9]*", s.strip()) for s in items),
            "array_shape")
    return tuple(int(v) for v in items)


def uncomment(source):
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", source.decode("utf-8"), flags=re.S)


def check_mapping(ini, source):
    # Check every cell, including both edges, without compiling caller input.
    core = uncomment(source)
    ini = re.sub(r"\\\r?\n", "", ini)
    for axis, name, count, macro in (("x", "kRowMap", 40, "NVT_ROWS"),
                                     ("y", "kColumnMap", 60, "NVT_COLUMNS")):
        nodes = numbers(core, rf"\b{name}\s*\[\s*{macro}\s*\]\s*=\s*\{{([^}}]*)\}}\s*;", count)
        grid = numbers(ini, rf"\bdefault_mapping_{axis}\s*=\s*\{{([^}}]*)\}}", 2400)
        require(all(value == nodes[i // 60 if axis == "x" else i % 60]
                    for i, value in enumerate(grid)), "mapping_" + axis)


def check_tilt(pen, source):
    signal = uncomment(source)
    for name, key in (("angles", "stylus_angle"), ("normal", "stylus_coor_diff"),
                      ("pro", "stylus_2_coor_diff")):
        values = numbers(signal, rf"\b{name}\s*\[\s*\]\s*=\s*\{{([^}}]*)\}}\s*;", 6)
        require(values == pen[key], "tilt_" + key)


def check_ini(data, source, signal):
    ini = data.decode("ascii")
    settings = {name: {} for name in CONFIG}
    section = None
    for raw in ini.splitlines():
        line = raw.partition("#")[0].strip()
        if re.fullmatch(r"[A-Za-z_]\w*", line):
            section = line
        key, sep, value = line.partition("=")
        key = key.strip()
        if not sep or key not in CONFIG.get(section, {}):
            continue
        require(key not in settings[section], "ini_duplicate")
        value = value.strip()
        if value.startswith("{") and value.endswith("}"):
            value = tuple(int(item) for item in value[1:-1].split(","))
        else:
            value = int(value)
        settings[section][key] = value
    require(settings == CONFIG, "ini_schema")
    check_mapping(ini, source)
    pen = settings["stylus"]
    check_tilt(pen, signal)
    counts = [pen["stylus_num_col" + i] * pen["stylus_num_row" + i] for i in "12"]
    pen_size = 56 + 4 * sum(counts)
    require(pen_size == 3896 and 64 + pen_size + 1200 + 16 == 5176, "panel_geometry")
    return dict(frame_data_type=3, rows=40, cols=60, samples_per_plane=counts * 2,
                pen_block_bytes=pen_size, display=[2136, 3200], flip=[0, 0, 0],
                matched_xy_cells=2400, tilt_profiles=["M80p", "P81c"])


def elf_sections(data, module):
    require(data[:6] == b"\x7fELF\x02\x01", "elf_format")
    require(struct.unpack_from("<HH", data, 16) == (1 if module else 3, 183), "elf_arch")
    start = struct.unpack_from("<Q", data, 40)[0]
    size, count, index = struct.unpack_from("<HHH", data, 58)
    require(size == 64 and index < count and start + size * count <= len(data), "elf_table")

    def section(i):
        key, kind, _, _, offset, length = struct.unpack_from("<IIQQQQ", data, start + size * i)
        if kind == 8:  # SHT_NOBITS
            return key, b""
        require(offset + length <= len(data), "elf_section")
        return key, data[offset:offset + length]

    names = section(index)[1]
    result = {}
    for i in range(count):
        key, payload = section(i)
        label = names[key:names.index(b"\0", key)]
        if label in (b".note.gnu.build-id", b".note.android.ident", b".modinfo", b".BTF"):
            require(label not in result, "elf_duplicate_section")
            result[label] = payload
    return result


def check_btf(raw, nt):
    """Check struct layouts and enums in this kernel build's split BTF."""
    magic, version, _, header, toff, tlen, soff, slen = struct.unpack_from("<HBB5I", raw)
    require((magic, version) == (0xEB9F, 1) and toff + tlen == soff
            and header + soff + slen <= len(raw), "btf_header")
    strings = raw[header+soff:header+soff+slen]

    def label(offset):
        # Size of the common kernel BTF string table for these two .ko files.
        local = offset - 0x23E644
        if local < 0:
            return None
        return strings[local:strings.index(b"\0", local)].decode("ascii")

    expect = {
        "common_data": (4, 520, {"touch_id": 0, "data_buf": 8}),
        "common_data_cmd": (6, 4, {"SET_LONG_VALUE": 7}),
        "common_data_mode": (6, 4, {"THP_HAL_STYLUS_PRESSURE": 1088,
                                     "THP_HAL_STYLUS_ACTIVE": 1089,
                                     "PENCILE_STYLUS_POSTURE": 20037}),
    }
    if nt:
        expect["tp_frame"] = (4, 5200, {"tp_raw": 24})
        expect["nvt_ts_mem_map"] = (4, 204, {"XM_HTC_POLL_INFO_ADDR": 200})
    else:
        expect["htc_ic_polldata"] = (4, 39, {"ic_fw_v": 4, "numCol": 14, "numRow": 15,
                                               "frame_data_type": 32, "mutual_len": 33})
        expect["poll_notify_type"] = (6, 4, {"FRAME_DATA_NOTIFY": 1})
    p, end = header + toff, header + toff + tlen
    while p < end:
        name, info, size = struct.unpack_from("<III", raw, p)
        p += 12
        kind, count = (info >> 24) & 31, info & 65535
        require(1 <= kind <= 19, "btf_kind")
        n = {1: 4, 3: 12, 4: 12*count, 5: 12*count, 6: 8*count, 13: 8*count,
             14: 4, 15: 12*count, 17: 4, 19: 12*count}.get(kind, 0)
        require(p + n <= end, "btf_extent")
        key = label(name)
        if key in expect and kind in (4, 6):
            target, length, fields = expect.pop(key)
            require((kind, size) == (target, length), "btf_size")
            fmt = "<III" if kind == 4 else "<II"
            members = {label(record[0]): record[-1]
                       for record in struct.iter_unpack(fmt, raw[p:p+n])}
            scale = 8 if kind == 4 else 1
            require(all(members.get(k) == v * scale for k, v in fields.items()), "btf_fields")
        p += n
    require(not expect, "btf_missing")


def check_map(data, has_posture):
    # This is a checker for the two pinned maps, not a generic HID decoder.
    inputs = {}
    report = bits = count = maximum = minimum = None
    pos = depth = 0
    while pos < len(data):
        item = data[pos]
        n = (0, 1, 2, 4)[item & 3]
        pos += 1
        require(item != 0xFE and pos + n <= len(data), "hid_item")
        value = int.from_bytes(data[pos:pos+n], "little")
        pos += n
        tag = item & 0xFC
        if tag == 0xA0:
            depth += 1
        elif tag == 0xC0:
            depth -= 1
            require(depth >= 0, "hid_collection")
        elif tag == 0x84:
            report = value
        elif tag == 0x74:
            bits = value
        elif tag == 0x94:
            count = value
        elif tag == 0x14:
            minimum = value
        elif tag == 0x24:
            maximum = value
        elif tag == 0x80:
            require(depth > 0 and report and bits and count, "hid_fields")
            inputs.setdefault(report, []).append((bits, count, minimum, maximum, value))
    require(depth == 0 and inputs.get(5) == [(16, 4, 0, 16384, 6), (8, 6, 0, 255, 6)],
            "hid_pressure")
    sizes = {r: sum(i[0] * i[1] for i in fields) for r, fields in inputs.items()}
    require(sizes == ({1: 32, 2: 8, 5: 112, 6: 160} if has_posture else {1: 32, 2: 8, 5: 112}),
            "hid_sizes")
    return dict(id5_payload_bytes=sizes[5] // 8, id5_with_id=1 + sizes[5] // 8,
                id6_payload_bytes=sizes.get(6, 0) // 8)


def check_elf(key, data):
    module = key.endswith("_ko")
    sections = elf_sections(data, module)
    note = sections[b".note.gnu.build-id"]
    expected = BUILD_IDS[key]
    require(struct.unpack_from("<III", note) == (4, len(expected)//2, 3)
            and note[12:16] == b"GNU\0" and note[16:].hex() == expected, "build_id")
    result = dict(build_id=expected)
    if module:
        modinfo = sections[b".modinfo"].split(b"\0")
        name = b"nt36532_touch" if key == "nt_ko" else b"xiaomi_touch"
        release = b"6.1.68-android14-11-g31a520d9b865-dirty"
        version = b"nvt_version_2024.01.13-001" if key == "nt_ko" else b"2024.09.02-01"
        require(version + b"\0" in data, "module_version")
        require(b"name=" + name in modinfo and
                any(entry.startswith(b"vermagic=" + release + b" ") for entry in modinfo),
                "module_info")
        check_btf(sections[b".BTF"], key == "nt_ko")
        result.update(kernel=release.decode(), version=version.decode(), btf=True, pressure_mode=1088)
    else:
        android = sections[b".note.android.ident"]
        api = struct.unpack_from("<I", android, 20)[0]
        require(android[12:20] == b"Android\0" and
                api == {"service": 34, "touch_lib": 21, "bt_lib": 37}[key], "android_note")
        result["android_note_api"] = api
    if key == "service":
        require(b"/odm/lib64/libtouchreport.so\0" in data and
                b"thp_daemon_cmd_process\0" in data, "service_route")
    elif key == "touch_lib":
        version = "2025.11.04-0002-0002"
        require(version.encode() + b"\0" in data and b"thp_daemon_cmd_process\0" in data
                and b"project_infor.frame_data_type\0" in data, "touch_version")
        result["thp_build"] = version
    elif key == "bt_lib":
        result["M80p"] = check_map(data[0x149BAC:0x149BAC+115], False)
        result["P81c"] = check_map(data[0x149C3F:0x149C3F+137], True)
    return result


def verify(key, data):
    require(hashlib.sha256(data).hexdigest() == DIGESTS[key], "different_release_or_content")
    if key == "firmware":
        return check_firmware(data)
    if key == "ini":
        touch = Path(__file__).resolve().parents[1]
        return check_ini(data, read_file(touch / "NvtTouchCore.c"), read_file(touch / "PenSignal.h"))
    return check_elf(key, data)


def self_test():
    def reject(check, *args):
        try:
            check(*args)
        except (ValueError, struct.error):
            return
        raise ValueError("expected_rejection")

    fw = bytearray(0x3C000)
    fw[-3:] = b"NVT"
    struct.pack_into("<III", fw, 0, 0x200, 0, 0x174D7)
    struct.pack_into("<III", fw, 12, 0x22000, 0x100000, 0x1409F)
    struct.pack_into("<HH", fw, 0x2B3DA, 5176, 17)
    struct.pack_into("<BB4xHH", fw, 0x2B3E6, 60, 40, 2136, 3200)
    struct.pack_into("<BHHH", fw, 0x2B3F8, 3, 4800, 0, 0)
    struct.pack_into("<BBBB", fw, 0x3B000, 17, 238, 60, 40)
    struct.pack_into("<H", fw, 0x3B022, 0x598F)
    check_firmware(fw)
    reject(verify, "firmware", fw)
    for offset in (0, 12, 0x2B3DA, 0x2B3E6, 0x2B3EC, 0x2B3F8, 0x3B001, 0x3B022):
        fw[offset] ^= 1
        reject(check_firmware, fw)
        fw[offset] ^= 1
    lines = []
    for section, values in CONFIG.items():
        lines.append(section)
        for k, v in values.items():
            value = "{" + ",".join(map(str, v)) + "}" if isinstance(v, tuple) else str(v)
            lines.append(k + "=" + value)
    def array(values):
        return "{" + ",".join(map(str, values)) + ",}"

    rows, cols = range(1, 41), range(101, 161)
    core = ("int kRowMap[NVT_ROWS]=" + array(rows) + ";\n" +
            "int kColumnMap[NVT_COLUMNS]=" + array(cols) + ";").encode()
    signal = (b"int angles[]={0,1500,3000,4500,6000,7000};\n"
              b"int normal[]={0,45,74,96,114,126};\nint pro[]={0,24,42,56,66,75};")
    lines += ["mapping", "default_mapping_x=" + array(r for r in rows for _ in cols),
              "default_mapping_y=" + array(c for _ in rows for c in cols)]
    ini = "\r\n".join(lines).encode()
    check_ini(ini, core, signal)
    for before, after in ((b"type=3", b"type=2"), (b"col1=12", b"col1=11"),
                          (b"24,42,56", b"25,42,56"), (b"45,74,96", b"45,73,96"),
                          (b"3000,4500", b"3000,4501"), (b"thd=45", b"thd=44"),
                          (b"rate=7", b"rate=8"), (b"40,40,40", b"40,39,40"),
                          (b"159,160,", b"159,161,")):
        reject(check_ini, ini.replace(before, after, 1), core, signal)
    reject(check_ini, ini + b"\nstylus\nstylus_en=1", core, signal)
    reject(check_ini, ini, core.replace(b"39,40,", b"39,41,"), signal)
    reject(check_ini, ini, core.replace(b"159,160,", b"159,"), signal)
    for field in (b"1500", b"114", b"66"):
        reject(check_ini, ini, core, signal.replace(field, b"1"))
    # Synthetic single collection, no vendor report map or original pen samples.
    for posture in (False, True):
        desc = bytearray((0xA1, 1))
        for rid, bits, count, upper, flags in ((1, 8, 4, 255, 2), (2, 8, 1, 255, 2),
                                               (6, 8, 20, 255, 2), (5, 16, 4, 16384, 6),
                                               (5, 8, 6, 255, 6)):
            if rid != 6 or posture:
                desc.extend((0x85, rid, 0x75, bits, 0x95, count, 0x15, 0, 0x26,
                             upper & 255, upper >> 8, 0x81, flags))
        desc.append(0xC0)
        check_map(desc, posture)
        reject(check_map, desc, not posture)
        reject(check_map, desc[:-1], posture)
        desc[-2] ^= 1
        reject(check_map, desc, posture)
    reject(elf_sections, b"invalid", True)
    reject(check_btf, bytes(24), False)


class Options(argparse.ArgumentParser):
    def error(self, message):
        self.print_usage(sys.stderr)
        self.exit(2, "Invalid arguments. See --help.\n")


def main():
    parser = Options(description=__doc__, allow_abbrev=False)
    parser.add_argument("--self-test", action="store_true", help="synthetic checks (default with no files)")
    for key in DIGESTS:
        help_text = "compare with NvtTouchCore.c and PenSignal.h in this tree" if key == "ini" else None
        parser.add_argument("--" + key.replace("_", "-"), metavar="FILE", help=help_text)
    args = vars(parser.parse_args())
    report = {}
    if args.pop("self_test") or all(path is None for path in args.values()):
        self_test()
        report["self_test"] = "passed"
    ok = True
    for key, path in args.items():
        if path is None:
            continue
        try:
            report[key] = verify(key, read_file(path))
        except Mismatch as exc:
            ok = False
            report[key] = {"error": str(exc)}
        except (OSError, KeyError, ValueError, struct.error):
            ok = False
            # Do not echo paths, caller-provided content or values from other builds.
            report[key] = {"error": "unreadable"}
    print(json.dumps({"ok": ok, "checks": report}, sort_keys=True))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
