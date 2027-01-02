#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Verify supplied MUYU OS4.0.4.0 keyboard artifacts without running Android code."""

import argparse
import hashlib
import io
import json
import os
import stat
import struct
import sys
import xml.etree.ElementTree as ET
import zipfile


FILES = {
    "jar": ("miui-services.jar", "14a8596bc4f45cea84003887a7d1b3ec8dd5ab338b52d1e1ee49aa9e9a309650"),
    "service": ("keyboardnanoapp AIDL service", "8e148fc3f129dbc64b8065179eece69f3d6159b35e437cd24459c2938924a490"),
    "features": ("muyu.xml", "378d0091d4706949b2e13a97b4ef126cc8daaa8e66ce21c53f3fddf43c369c19"),
    "driver": ("nanosic_driver.ko", "61e85611eb11439721000c860368ed3e7e665425edd3206522cd962a47d44ce2"),
}
BUILD_ID = {
    "service": "3aa44c801dcb241b5712d0150b6ca011",
    "driver": "4be80b26d2c11c3a1d629315f749d2e232bbc7a5",
}
CONSTANTS = {
    "SEND_COMMAND_BYTE_LONG": 68, "SEND_TYPE": 0x32, "SEND_SERIAL_NUMBER": 0,
    "SEND_REPORT_ID_SHORT_DATA": 0x4E, "REPLENISH_PROTOCOL_COMMAND": 0x31,
    "PAD_ADDRESS": 0x80, "KEYBOARD_ADDRESS": 0x38,
    "COMMAND_CHECK_MCU_STATUS": 0xA1, "COMMAND_RESPONSE_MCU_STATUS": 0xA2,
    "COMMAND_FEATURE_TOUCHPAD_ENABLE": 0x21, "COMMAND_FEATURE_BACKLIGHT": 0x23,
    "COMMAND_FEATURE_KB_POWER": 0x25, "COMMAND_FEATURE_KB_SLEEP": 0x28,
    "COMMAND_FEATURE_TIPS_LIGHT": 0x2E, "COMMAND_FEATURE_TIPS_LIGHT_XM2022": 0x26,
    "COMMAND_FEATURE_RESPONSE": 0xF0, "COMMAND_SUCCESS_RUN": 0,
}
LIMIT = 32 * 1024 * 1024


class Mismatch(ValueError):
    """Only constant diagnostic codes may be included in the report."""


def require(ok, code):
    if not ok:
        raise Mismatch(code)


def read_file(path):
    before = os.lstat(path)
    require(stat.S_ISREG(before.st_mode) and 0 < before.st_size <= LIMIT, "not_regular_or_size")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as src:
        after = os.fstat(fd)
        require(stat.S_ISREG(after.st_mode) and os.path.samestat(before, after), "changed")
        data = src.read(LIMIT + 1)
        require(len(data) == before.st_size, "changed")
        return data


def u32(buf, pos):
    return struct.unpack_from("<I", buf, pos)[0]


def leb(buf, pos):
    value = 0
    for shift in range(0, 35, 7):
        b = buf[pos]
        pos += 1
        value |= (b & 127) << shift
        if b < 128:
            return value, pos
    raise Mismatch("uleb128")


def switch_targets(buf, pc, begin, end):
    """DEX sparse-switch keys are signed. Offsets count 16-bit code units."""
    require(begin <= pc and pc + 6 <= end <= len(buf) and buf[pc] == 0x2C, "switch")
    table = pc + 2 * struct.unpack_from("<i", buf, pc + 2)[0]
    require(begin <= table and table + 4 <= end, "switch_table")
    ident, count = struct.unpack_from("<HH", buf, table)
    require(ident == 0x200 and table + 4 + 8 * count <= end, "switch_payload")
    keys = struct.unpack_from("<%di" % count, buf, table + 4)
    offsets = struct.unpack_from("<%di" % count, buf, table + 4 + 4 * count)
    require(sorted(set(keys)) == list(keys), "switch_order")
    targets = {key: pc + 2 * off for key, off in zip(keys, offsets)}
    require(all(begin <= dst < end for dst in targets.values()), "switch_target")
    return targets


class Dex:
    """Small metadata reader only used on the exact pinned classes.dex."""

    def __init__(self, data):
        self.data = data
        require(data[:8] == b"dex\n039\0" and u32(data, 32) == len(data)
                and u32(data, 40) == 0x12345678, "dex_header")

    def string(self, index):
        off = u32(self.data, u32(self.data, 60) + index * 4)
        _, first = leb(self.data, off)
        return self.data[first:self.data.index(b"\0", first)].decode("ascii")

    def member(self, table, index):
        return self.string(u32(self.data, u32(self.data, table) + index * 8 + 4))

    def keyboard_class(self, name, offset):
        buf = self.data
        require(u32(buf, 100) <= offset < u32(buf, 100) + 32*u32(buf, 96), "class_def")
        desc = self.string(u32(buf, u32(buf, 68) + 4*u32(buf, offset)))
        require(desc == "Lcom/android/server/input/padkeyboard/" + name + ";", "dex_class")
        cursor = u32(buf, offset + 24)
        counts = []
        for _ in range(4):
            count, cursor = leb(buf, cursor)
            counts.append(count)
        fields, methods = [], {}
        for group, count in enumerate(counts):
            idx = 0
            for _ in range(count):
                delta, cursor = leb(buf, cursor)
                idx += delta
                _, cursor = leb(buf, cursor)  # access flags
                if group == 0:
                    fields.append(self.member(84, idx))
                elif group >= 2:
                    code, cursor = leb(buf, cursor)
                    methods.setdefault(self.member(92, idx), []).append(code)
        return fields, methods

    def constants(self):
        offset = 0x197EF0
        fields, _ = self.keyboard_class("iic/IICCommandMaker", offset)
        n, pos = leb(self.data, u32(self.data, offset + 28))
        require(n <= len(fields), "static_values")
        values = {}
        for name in fields[:n]:
            tag = self.data[pos]
            kind = tag & 31
            pos += 1
            if kind in (30, 31):  # null or boolean
                continue
            width = 1 + (tag >> 5)
            if name in CONSTANTS:
                require(kind in (0, 4), "constant_type")
                values[name] = int.from_bytes(self.data[pos:pos+width], "little")
            pos += width
        require(values == CONSTANTS, "command_constants")
        return values


def check_jar(data):
    with zipfile.ZipFile(io.BytesIO(data)) as jar:
        info = jar.getinfo("classes.dex")
        require(info.file_size == 12123684, "dex_size")
        buf = jar.read(info)
    dex = Dex(buf)
    constants = dex.constants()
    _, dispatch = dex.keyboard_class("iic/IICProtocolDispatcher", 0x197FF0)
    _, features = dex.keyboard_class("feature/AbstractFeature", 0x1976F0)
    _, keyboard = dex.keyboard_class("iic/IICKeyboard", 0x197FD0)
    require(dispatch["responseFromKeyboard"] == [0x418450] and
            dispatch["parseKeyboardStatus"] == [0x417FC0] and
            dispatch["checkDataPkgSum"] == [0x417B64] and
            keyboard["wakeKeyboard"] == [0x417B40], "dispatch_methods")
    code = dispatch["responseFromKeyboard"][0]
    start = code + 16
    targets = switch_targets(buf, start + 2 * 18, start, start + 2 * u32(buf, code + 12))
    require(targets[-16] == 0x418742 and targets[-94] == 0x4187AE and
            targets[0x25] == 0x41863A and 0x21 not in targets, "reply_cases")
    effect = targets[0x23]
    require(effect == targets[0x26] == targets[0x2E] == 0x4186AA, "effect_branch")
    # Confirm the register operands for p[4], p[7], p[5] and the direct echo.
    def index_at(pc):
        require(buf[pc] == 0x48 and buf[pc+2] == 10, "aget_byte")
        reg = buf[pc+3]
        literals = {buf[start+2*i+1] & 15: buf[start+2*i+1] >> 4
                    for i in (7, 12, 13, 14) if buf[start+2*i] == 0x12}
        return literals[reg]

    require(index_at(start+16) == 4 and index_at(targets[-16]) == 7
            and index_at(targets[-16]+8) == 5 and index_at(targets[-94]) == 7,
            "reply_index")
    require(index_at(effect+8) == 4 and index_at(effect+12) == 6 and
            dex.member(92, struct.unpack_from("<H", buf, effect+18)[0]) == "notifyEffectKeyboard",
            "effect_value")
    require(features["waitResult"] == [0x40E310] and
            features["onEffectValueChanged"] == [0x40E198], "effect_methods")
    wait = features["waitResult"][0] + 16
    require(buf[wait+58] == 0x16 and struct.unpack_from("<h", buf, wait+60)[0] == 50
            and dex.member(92, struct.unpack_from("<H", buf, wait+64)[0]) == "postDelayed",
            "repeat_delay")
    return dict(dex="039", constants=len(constants), success_status=constants["COMMAND_SUCCESS_RUN"],
                response_status_index=7, effect_commands=["23", "26", "2e"],
                effect_value_index=6, repeat_delay_ms=50)


def check_features(data):
    tree = ET.fromstring(data)
    nodes = [n for n in tree.iter("bool") if n.get("name") == "support_iic_keyboard"]
    require(len(nodes) == 1 and (nodes[0].text or "").strip() == "true", "iic_feature")
    return dict(support_iic_keyboard=True)


def check_elf(key, data):
    require(data[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<HH", data, 16)
            == (3 if key == "service" else 1, 183), "elf_header")
    note = 0x380 if key == "service" else 0x1C380
    ident = bytes.fromhex(BUILD_ID[key])
    require(struct.unpack_from("<III", data, note) == (4, len(ident), 3) and
            data[note+12:note+16+len(ident)] == b"GNU\0" + ident, "build_id")
    if key == "service":
        require(b"/dev/nanodev0\0" in data and b"keyboardnanoapp_aidl-V1-ndk.so\0" in data,
                "service_metadata")
    else:
        for symbol in (b"Nanosic_i2c_parse", b"Nanosic_chardev_client_write",
                       b"Nanosic_chardev_fops_write", b"Nanosic_i2c_write"):
            require(symbol + b"\0" in data, "driver_symbols")
    return dict(build_id=BUILD_ID[key])


def verify(key, data):
    require(hashlib.sha256(data).hexdigest() == FILES[key][1], "different_release_or_content")
    if key == "jar":
        return check_jar(data)
    if key == "features":
        return check_features(data)
    return check_elf(key, data)


def self_test():
    def reject(check, *args):
        try:
            check(*args)
        except Mismatch:
            return
        raise Mismatch("expected_rejection")

    xml = b'<bool name="support_iic_keyboard">true</bool>'
    check_features(xml)
    reject(check_features, xml.replace(b"true", b"false"))
    reject(check_features, b"<root>" + xml * 2 + b"</root>")
    reject(verify, "features", xml)
    require(leb(bytes((0x81, 2)), 0) == (257, 2), "uleb_test")
    reject(leb, bytes((0x80,)) * 5, 0)
    # Synthetic sparse-switch with one backward and one forward branch.
    buf = bytes(8) + struct.pack("<HiHHH4i", 0x2C, 4, 0, 0x200, 2, -16, 35, -2, 3)
    require(switch_targets(buf, 8, 0, len(buf)) == {-16: 4, 35: 14}, "switch_test")
    reject(switch_targets, buf, 8, 0, len(buf)-1)
    reject(switch_targets, buf, 8, 6, len(buf))
    # Independently stated request checksums for this short-command envelope.
    for op, value, expected in ((0x21, 1, 0x5A), (0x23, 50, 0x8D), (0x25, 1, 0x5E),
                                (0x2E, 0xFD, 0x63), (0x2E, 0xF3, 0x59), (0xA1, 1, 0xDA)):
        inner = bytes((0x4E, 0x31, 0x80, 0x38, op, 1, value))
        require((sum(inner) & 255) == expected, "request_sum")
        packet = bytes((0xAA, 66, 0x32, 0)) + inner + bytes((expected,)) + bytes(56)
        require(len(packet) == 68 and len(packet[2:]) == packet[1], "request_size")
    # Synthetic inner reports used in the documentation. F0 lacks a value.
    for op, value, echo, receipt in ((0x21, 1, 0x2E, 0x1E), (0x23, 50, 0x61, 0x20),
                                     (0x25, 1, 0x32, 0x22), (0x2E, 0xFD, 0x37, 0x2B),
                                     (0x2E, 0xF3, 0x2D, 0x2B)):
        header = bytes((0x22, 0x31, 0x38, 0x80))
        require((sum(header) + op + 1 + value) % 256 == echo, "echo_sum")
        require((sum(header) + 0xF0 + 2 + op) % 256 == receipt, "receipt_sum")
    for state, checksum in ((0x23, 0xDE), (0x43, 0xFE), (0x01, 0xBC), (0, 0xBB)):
        status = bytes((0x23, 0x31, 0x38, 0x80, 0xA2, 13, 1, 0, 255, state)) + bytes(9)
        require(len(status) == 6 + status[5] and sum(status) % 256 == checksum, "status_sum")


class Options(argparse.ArgumentParser):
    def error(self, message):
        self.print_usage(sys.stderr)
        self.exit(2, "Invalid arguments. See --help.\n")


def main():
    parser = Options(description=__doc__, allow_abbrev=False)
    parser.add_argument("--self-test", action="store_true", help="in-memory tests, default without files")
    for key, (label, _) in FILES.items():
        parser.add_argument("--" + key, metavar="FILE", help=label)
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
        except (OSError, ValueError, IndexError, KeyError, struct.error, zipfile.BadZipFile, ET.ParseError):
            ok = False
            report[key] = {"error": "unreadable"}
    print(json.dumps({"ok": ok, "checks": report}, sort_keys=True))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
