#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only O81 accessory firmware checks. Only explicitly supplied files are opened."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import stat
import struct
import sys

# The three stock Keyboard_Upgrade_* files are byte-identical. Check the
# contents, not the basename. These digests identify a specific release;
# they are not a signature or permission to program hardware.
PINS = {
    "mcu": (82716, "69495bc12b38605be8dbb2c214c4ee4d93b466a79369d60f19c556054c303f0c"),
    "keyboard": (63152, "41a01a0a08e5bbcaf6bf6078abfeb9910daee4d4ba2ae633561fdcb30aa7004b"),
    "touchpad": (55280, "d40d9f0c60bf5b737cacdcce33a6144d7048274c785e14bf7e0e9cd2c0b097e9"),
}
REPORT_BYTES = {2: 8, 5: 9, 6: 5, 0x19: 21, 0x22: 16, 0x23: 32,
                0x24: 64, 0x26: 64, 0x4E: 32, 0x4F: 64}
# Immediate fields from the ordinary input handlers, by file offset, mask,
# expected value. These checks are specific to the pinned builds. The small
# fields alone cannot identify an instruction or validate another version.
INPUT_FIELDS = {
    "mcu": {
        "mouse_link": ((0x12042, 31, 7), (0x12046, 255, 2), (0x1205C, 255, 8)),
        "keyboard_link": ((0x12070, 31, 8), (0x120AA, 255, 5), (0x12130, 255, 9)),
        "consumer_link": ((0x12168, 31, 4), (0x121A2, 255, 6), (0x124DC, 255, 5)),
        # Shift down the high nibble of one byte, store a separate ID byte.
        "contact_id": ((0x11F5E, 31, 4), (0x11F60, 31, 1), (0x11F80, 4095, 20)),
        # Two reloads of 0xa0 << 1, compare after decrement against two.
        "release_counter": ((0x12096, 255, 160), (0x12098, 31, 1),
                            (0x1218E, 255, 160), (0x12190, 31, 1),
                            (0x1268E, 31, 2), (0x12710, 31, 2)),
        "timer_divider": ((0xBD20, 65535, 500), (0x10CC0, 4095, 1)),
    },
    "keyboard": {
        "keyboard_pack": ((0x491C, 255, 6), (0x492A, 255, 8), (0x492E, 255, 0x61)),
        # Two candidates loaded from the scan list. Store both low bytes
        # then their high bytes, shifted down by eight, on channel 0x62.
        "consumer_candidates": ((0x9558, 4095, 0x24), (0x9554, 4095, 0x25)),
        "consumer_pack": ((0x497A, 4095, 0), (0x497E, 4095, 2), (0x4980, 31, 8),
                          (0x4982, 31, 8), (0x4986, 4095, 1), (0x498A, 4095, 3),
                          (0x498C, 255, 4), (0x4990, 255, 0x62)),
        # Both scan paths shift the ID left four bits before a byte store.
        "contact_pack": ((0x87E0, 31, 4), (0x8922, 31, 4), (0x49D0, 255, 3),
                         (0x49D8, 255, 0x63)),
    },
}
COMBO_BRANCHES = {0x1E: 0x94D2, 0x1F: 0x94F0, 0x24: 0x9570, 0x25: 0x957A,
                  0x26: 0x9584, 0x27: 0x958E, 0x29: 0x94F8, 0x2A: 0x9568,
                  0x2D: 0x9598, 0x2E: 0x95A2}

# FTS5452 application operands are big-endian, unlike its container header.
# Only scalar operands from the input path are sampled. The two alternating
# buffers have the same format and are one report width apart.
FTS_FIELDS = {
    "fts_calls": ((0x5FD0, 0x9446 - 0x1C80), (0x5FD3, 0x8CBA - 0x1C80),
                  (0x8D1A, 0x21A5 - 0x1C80)),
    "fts_buffers": ((0x6923, 0x2EA7), (0x6929, 0x2EBC), (0x6948, 21),
                    (0x8556, 0x2EA7), (0x855C, 0x2EBC),
                    (0x8D0A, 0x2EBC), (0x8D10, 0x2EA7), (0x8D16, 21)),
    "fts_limit": ((0x6C21, 0x237A), (0x6CD5, 0x2E57), (0x449A, 0x2E57),
                  (0x449E, 0x237A), (0x8E4B, 0x237A)),
    "fts_offsets": ((0x8D27, 1), (0x8E30, 3), (0x8E0F, 4), (0x8E1C, 6), (0x8E59, 20)),
    "fts_x": ((0x945E, 0x2297), (0x9462, 3199), (0x9468, 5120),
              (0x946F, 0x2297), (0x8D8B, 0x2297)),
    "fts_y": ((0x9473, 0x2299), (0x9477, 2135), (0x947D, 2304),
              (0x9484, 0x2299), (0x8D8F, 0x2299)),
}
FTS_BYTES = {
    "fts_id": ((0x8D1D, 0x19),),
    "fts_default_slots": ((0x6C1E, 3), (0x6CD2, 3)),
    "fts_stride": ((0x8E27, 6), (0x8EE6, 6), (0x8EF8, 6)),
    "fts_flags": ((0x8DCE, 2), (0x8DFC, 1), (0x8E41, 4)),
    # State 1 skips the tip bit and the increment of the raw tip count.
    "fts_lift": ((0x8DD8, 1), (0x8DDA, 0x8E02 - 0x8DDB)),
}


class Mismatch(ValueError):
    """Never include file names, raw data or device identifiers in errors."""


def require(condition, reason):
    if not condition:
        raise Mismatch(reason)


def read_regular(path, size):
    before = os.lstat(path)
    require(stat.S_ISREG(before.st_mode), "not_regular")
    require(before.st_size == size, "wrong_file_size")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as file:
        current = os.fstat(fd)
        require(stat.S_ISREG(current.st_mode) and os.path.samestat(before, current),
                "changed_file")
        data = file.read(size + 1)
    require(len(data) == size, "wrong_file_size")
    return data


def get16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def get32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def check_input_fields(kind, data):
    for name, fields in INPUT_FIELDS[kind].items():
        require(all(get16(data, pc) & mask == expected for pc, mask, expected in fields), name)


def check_touchpad_input(data):
    def word(offset):
        return struct.unpack_from(">H", data, offset)[0]

    for name, fields in FTS_FIELDS.items():
        require(all(word(pc) == value for pc, value in fields), name)
    for name, fields in FTS_BYTES.items():
        require(all(data[pc] == value for pc, value in fields), name)
    report_id = data[0x8D1D]
    width = word(0x8D16)
    slots, stride = data[0x6C1E], data[0x8E27]
    require(width == word(0x8D0A) - word(0x8D10) == 2 + slots * stride + 1
            == REPORT_BYTES[report_id], "fts_report_size")
    return dict(report_id=f"{report_id:02x}", report_bytes=width, default_slots=slots,
                contact_stride=stride, scale_max=[word(0x9462), word(0x9477)])


def check_keyboard_matrix(data):
    # A 16 by 8 scan grid. Only aggregates and the three positions used in
    # the combination example are checked here. No vendor keymap is bundled.
    require(get32(data, 0x9194) == 0xF13A, "matrix_pointer")
    grid = data[0xF13A:0xF1BA]
    usages = [key for key in grid if key != 0xFF]
    require(len(usages) == len(set(usages)) == 80 and
            {k for k in usages if k >= 0xE0} == set(range(0xE0, 0xE7)) and
            all(4 <= k <= 0xA4 or k >= 0xE0 for k in usages), "matrix_counts")
    require((grid[11*8], grid[15*8+3], grid[12*8+3]) == (0x71, 0x1E, 0x1F),
            "matrix_selector")
    for key, target in COMBO_BRANCHES.items():
        require(key in usages and 0x9434 + 2 * data[0x9434 + key - 0x1E] == target,
                "combination_table")
    require((data[0x94D2], data[0x94F2]) == (0x70, 0x6F), "combination_usages")
    return len(usages)


def section(data, start, end, tag, length_offset):
    # Each distinct format places a 64-byte header directly before its data.
    # The byte sum stored in the file differs from the runtime ROM word sum.
    h = data[start - 64:start]
    require(len(h) == 64 and h[:8] == tag, "header_type")
    require(sum(h[:63]) % 256 == h[63], "header_sum")
    length = get32(h, length_offset)
    require(0 < length == end - start and length % 4 == 0, "section_size")
    body = memoryview(data)[start:end]
    require(sum(body) == get32(h, length_offset + 4), "payload_sum")
    return h


def inspect(kind, data):
    require(len(data) == PINS[kind][0], "wrong_file_size")
    if kind == "mcu":
        boot = section(data, 0x2000, 0x751C, b"NANO IC1", 48)
        app = section(data, 0x8000, len(data), b"NANO IC0", 48)
        require(boot[31:48].split(b"\0", 1)[0] == b"XM_BOOT_V41", "boot_label")
        require(app[31:48].split(b"\0", 1)[0] == b"XM_O81_V209-0729", "app_label")
        require(get16(app, 7) == 0x8030 and get16(app, 29) == 0x0208, "mcu_variant")
        require(get32(app, 21) == 0x1FFF0044 and get32(app, 25) == 0x32061260, "mcu_target")
        table = data[0x13E08:0x13E08 + 78]
        widths = {i: size for i, size in enumerate(table, 2) if size}
        require(widths == REPORT_BYTES, "report_lengths")
        # The C-SKY dispatch table starts at 0x13e70 for link code 0x41.
        # File 0x8004 maps to the app entry, so addresses differ by that bias.
        bias = get32(app, 21) - 0x8004
        for code, pc in ((0x60, 0x12042), (0x61, 0x12070), (0x62, 0x12168),
                         (0x63, 0x11F10), (0x6B, 0x12318)):
            require(get32(data, 0x13E70 + 4 * (code - 0x41)) == bias + pc, "dispatch_table")
        check_input_fields(kind, data)
        require(struct.unpack_from("<f", data, 0xBCB8)[0] == 1_000_000.0, "timer_scale")
        for ptr, pc in ((0xBD54, 0xBAC0), (0xBAD8, 0x10C6C), (0x10D98, 0xFFB0)):
            require(get32(data, ptr) == bias + pc, "timer_callbacks")
        body = memoryview(data)[0x8000:]
        word_sum = sum(i for i, in struct.iter_unpack("<I", body)) & 0xFFFFFFFF
        return dict(role="bridge", boot="XM_BOOT_V41", app="XM_O81_V209-0729",
                    app_version_word="0208", code_bytes=len(body), code_sum=get32(app, 52),
                    word_sum=word_sum, contact_id_bits=4, consumer_wire_words=2,
                    table_bytes={f"{i:02x}": n for i, n in widths.items()})
    if kind == "keyboard":
        h = section(data, 0x3000, len(data), b"*WN8012*", 8)
        require(get32(h, 16) == 0x138 and get32(h, 20) == 0x20250704, "keyboard_header")
        require(get32(h, 32) == 0x32061260, "keyboard_target")
        require(data[0x3100:0x3114] == h[16:36], "keyboard_metadata_copy")
        check_input_fields(kind, data)
        populated = check_keyboard_matrix(data)
        return dict(role="keyboard", family="WN8012", header_word="0138",
                    code_bytes=get32(h, 8), code_sum=get32(h, 12), matrix_keys=populated,
                    consumer_candidates=2, contact_id_bits=4, max_contact_slots=3)
    h = section(data, 0x40, len(data), b"*TOUCH *", 8)
    require(get32(h, 16) == 0x0800, "touchpad_header")
    require(data[0x440:0x457] == b"V1.2_Apr 27 2021FTS5452", "touchpad_family")
    return dict(role="touchpad", family="FTS5452", header_word="0800",
                code_bytes=get32(h, 8), code_sum=get32(h, 12), **check_touchpad_input(data))


def verify(kind, data):
    report = inspect(kind, data)
    digest = hashlib.sha256(data).hexdigest()
    require(digest == PINS[kind][1], "other_build")
    return dict(report, file_bytes=len(data), sha256=digest)


def _synthetic(kind):
    # In-memory metadata fixtures only. Unspecified bytes stay zero. These
    # buffers contain no firmware instructions and never match a real image.
    data = bytearray(PINS[kind][0])
    for fields in INPUT_FIELDS.get(kind, {}).values():
        for pc, _, value in fields:
            struct.pack_into("<H", data, pc, value)

    def finish(start, end, tag, offset):
        base = start - 64
        data[base:base + 8] = tag
        struct.pack_into("<II", data, base + offset, end - start, sum(data[start:end]))
        data[start - 1] = sum(data[base:start - 1]) & 255

    if kind == "mcu":
        data[0x1FDF:0x1FEA] = b"XM_BOOT_V41"
        data[0x7FDF:0x7FEF] = b"XM_O81_V209-0729"
        struct.pack_into("<H", data, 0x7FC7, 0x8030)
        struct.pack_into("<IIH", data, 0x7FD5, 0x1FFF0044, 0x32061260, 0x0208)
        for i, n in REPORT_BYTES.items():
            data[0x13E08 + i - 2] = n
        for i, pc in enumerate((0x12042, 0x12070, 0x12168, 0x11F10)):
            struct.pack_into("<I", data, 0x13EEC + i * 4, 0x1FFE8040 + pc)
        struct.pack_into("<I", data, 0x13F18, 0x1FFFA358)
        struct.pack_into("<f", data, 0xBCB8, 1_000_000.0)
        for ptr, pc in ((0xBD54, 0xBAC0), (0xBAD8, 0x10C6C), (0x10D98, 0xFFB0)):
            struct.pack_into("<I", data, ptr, 0x1FFE8040 + pc)
        finish(0x2000, 0x751C, b"NANO IC1", 48)
        finish(0x8000, len(data), b"NANO IC0", 48)
    elif kind == "keyboard":
        for base in (0x2FD0, 0x3100):
            struct.pack_into("<II8xI", data, base, 0x0138, 0x20250704, 0x32061260)
        struct.pack_into("<I", data, 0x9194, 0xF13A)
        grid = bytearray([0xFF] * 128)
        grid[11*8], grid[15*8+3], grid[12*8+3] = 0x71, 0x1E, 0x1F
        # An artificial ascending layout, unrelated to the actual key order.
        keys = [k for k in range(4, 76) if k not in (0x1E, 0x1F)] + list(range(0xE0, 0xE7))
        grid[:len(keys)] = bytes(keys)
        data[0xF13A:0xF1BA] = grid
        for key, target in COMBO_BRANCHES.items():
            data[0x9434 + key - 0x1E] = (target - 0x9434) // 2
        data[0x94D2], data[0x94F2] = 0x70, 0x6F
        finish(0x3000, len(data), b"*WN8012*", 8)
    else:
        struct.pack_into("<I", data, 0x10, 0x0800)
        data[0x440:0x457] = b"V1.2_Apr 27 2021FTS5452"
        for fields in FTS_FIELDS.values():
            for pc, value in fields:
                struct.pack_into(">H", data, pc, value)
        for fields in FTS_BYTES.values():
            for pc, value in fields:
                data[pc] = value
        finish(0x40, len(data), b"*TOUCH *", 8)
    return data


def self_test():
    def rejected(kind, obj, expected):
        try:
            verify(kind, obj)
        except Mismatch as exc:
            require(str(exc) == expected, "unexpected_rejection")
        else:
            raise Mismatch("missed_rejection")

    for kind, start, length in (("mcu", 0x8000, 48), ("keyboard", 0x3000, 8), ("touchpad", 0x40, 8)):
        data = _synthetic(kind)
        rejected(kind, data, "other_build")
        rejected(kind, data[:-1], "wrong_file_size")
        rejected(kind, data + b"\0", "wrong_file_size")
        for index, reason in ((start - 64, "header_type"), (start - 1, "header_sum"),
                              (start, "payload_sum"), (len(data) - 1, "payload_sum")):
            data[index] ^= 1
            rejected(kind, data, reason)
            data[index] ^= 1
        offset = start - 64 + length
        struct.pack_into("<I", data, offset, 0xFFFFFFFC)
        data[start - 1] = sum(data[start - 64:start - 1]) & 255
        rejected(kind, data, "section_size")

    mcu = _synthetic("mcu")
    mcu[0x2001] = 1
    rejected("mcu", mcu, "payload_sum")
    mcu[0x2001] = 0
    # Swapping lengths preserves the additive checksum, but not the layout.
    a, b = 0x13E08 + 0x19 - 2, 0x13E08 + 0x22 - 2
    mcu[a], mcu[b] = mcu[b], mcu[a]
    rejected("mcu", mcu, "report_lengths")
    # Preserve the byte sum to exercise the input evidence checks directly.
    for groups, byte_offset in ((FTS_FIELDS, 1), (FTS_BYTES, 0)):
        for name, fields in groups.items():
            for pc, _ in fields:
                data = _synthetic("touchpad")
                index = pc + byte_offset
                # Alter a nonzero byte of the operand and compensate in
                # the unused last byte of the synthetic image.
                if byte_offset and not data[index]:
                    index -= 1
                data[index] -= 1
                data[-1] += 1
                rejected("touchpad", data, name)
    for kind, positions in (("mcu", ((0x11F5E, "contact_id"), (0x12168, "consumer_link"),
                                     (0x1268E, "release_counter"), (0xBD20, "timer_divider"),
                                     (0xBCB9, "timer_scale"), (0x10D98, "timer_callbacks"))),
                            ("keyboard", ((0x87E0, "contact_pack"), (0x9554, "consumer_candidates"),
                                          (0x497E, "consumer_pack"), (0x9434, "combination_table"),
                                          (0x94D2, "combination_usages"), (0xF13A, "matrix_counts")))):
        for index, reason in positions:
            data = _synthetic(kind)
            data[index] -= 1
            data[-1] += 1
            rejected(kind, data, reason)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="exercise synthetic inputs without external files")
    parser.add_argument("--mcu", type=Path, help="stock bridge MCU_Upgrade.bin")
    parser.add_argument("--keyboard", action="append", type=Path, help="stock Keyboard_Upgrade image, repeatable")
    parser.add_argument("--touchpad", type=Path, help="stock TouchPad_Upgrade image")
    args = parser.parse_args()
    if not any((args.self_test, args.mcu, args.keyboard, args.touchpad)):
        parser.error("select --self-test or supply a local image")
    result = {"images": []}
    try:
        if args.self_test:
            self_test()
            result["self_test"] = "passed"
        for kind, paths in (("mcu", [args.mcu]), ("keyboard", args.keyboard or []),
                            ("touchpad", [args.touchpad])):
            for path in paths:
                if path is not None:
                    data = read_regular(path, PINS[kind][0])
                    result["images"].append(verify(kind, data))
    except (Mismatch, OSError) as error:
        reason = str(error) if isinstance(error, Mismatch) else "read_error"
        print(json.dumps({"rejected": reason}), file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
