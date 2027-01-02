#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read-only O81 Bluetooth transport evidence. No device access or packet capture.

Pass each input explicitly. Binary offsets are specific to the stock OS4.0.4.0
images. Only the named controller fields are returned, never input paths,
addresses of Bluetooth peers, raw NVM data, or log lines.
"""

import argparse
import hashlib
import json
import os
import re
import stat
import struct
import sys


BUILD = b"BTFW.HAMILTON.2.0.1-00355-PATCHZ-1.87342.4.134535.5"
GKI = b"6.1.157-android14-11-g2de7246565ac-mi"
PINS = {
    "btfm": (1716224, "644ed9d5a32d42c3784b64d5afa35219be569fb822d46d6584e0dc4a27d41d3e"),
    "patch": (266260, "1f4948c6656268edd2ac872b2c00e8197201f90b6f5153709bece5f63f1bace9"),
    "nvm": (9492, "d2efc2ea06d7b69a42255d5a9294840f58ea4c9aad8a7f8c07ca033f2e2f1975"),
    "hal10": (717680, "7ee27cc2b119dc8c82535ff3b03a1511dfff379fd7ca1195e42555ac2c296866"),
    "hal11": (59408, "659df7d0559c4541f83956a983550daf807d23e35ee3c8cfde713fd7c8773f0c"),
    "slim": (103704, "06fabb9c977cd823c9ded26a7a6d308872e3d56ee7e5206bd9c85e53da0b5f84"),
    "btpower": (186568, "ed7b10ea4af746c1ef252e87df7f49872240febd6c708eb68334e27d5525701f"),
    "geni": (260976, "746859f5c600d19e1dd8b4b323e04adf1336757efc59f00532b50497e53d88b7"),
    "hci_uart": (238097, "4c485c2a1a9f53c81df8843c197be7cff488b6f29caaf838af7c2a06c67f6968"),
    "btqca": (44681, "822ca8ce4043cb63e2661d77e3a9f401f1ae693e98ab8f98f074b9555c021286"),
    "bluetooth": (1493521, "f3e64d472ef94881af4f3af23f6b61dfc7347bfa6c830c1e3d8e6643091793fe"),
}


class Mismatch(ValueError):
    """Report a fixed reason without reproducing the input."""


def require(ok, reason):
    if not ok:
        raise Mismatch(reason)


def read_file(role, path):
    original = os.lstat(path)
    require(stat.S_ISREG(original.st_mode), "not_regular")
    n = original.st_size
    require(0 < n <= 8 * 1024 * 1024 and
            (role not in PINS or n == PINS[role][0]), "file_size")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        now = os.fstat(fd)
        require(stat.S_ISREG(now.st_mode) and os.path.samestat(original, now), "file_changed")
        if role == "boot_log":
            # Extract only the three controller setup lines. No HCI traces
            # or user content are reported or stored in the evidence output.
            prefix = b"Sm8750Bluetooth: level 4: "
            data = [line[:232] for line in stream if line.startswith(
                (prefix + b"version product ", prefix + b"3200000 bit/s ", prefix + b'build "'))]
        else:
            data = stream.read(n + 1)
            require(len(data) == n, "file_changed")
        after = os.fstat(fd)
        require(after.st_size == n and after.st_mtime_ns == original.st_mtime_ns, "file_changed")
        return data


def u16(data, offset):
    return struct.unpack_from("<H", data, offset)[0]


def u32(data, offset):
    return struct.unpack_from("<I", data, offset)[0]


def check_patch(data):
    require(len(data) == PINS["patch"][0] and data[0] == 1 and
            u32(data, 0) >> 8 == len(data) - 4, "patch_length")
    require(data[14] == 3 and struct.unpack_from("<HHH", data, 16) ==
            (0x19, 0x200, 0x73F6), "patch_variant")
    return dict(product="0019", rom="0200", patch_word="73f6", tlv_mode=3)


def check_nvm(data):
    require(len(data) == PINS["nvm"][0] and data[0] == 2 and
            u32(data, 0) >> 8 == len(data) - 4, "nvm_length")
    # Skip all other tag bodies, including any address fields.
    pos, count, selected = 4, 0, {}
    while pos < len(data):
        require(pos + 12 <= len(data), "nvm_header")
        tag, size = struct.unpack_from("<HH", data, pos)
        end = pos + 12 + size
        require(end <= len(data), "nvm_bounds")
        if tag in (17, 27):
            require(tag not in selected and size >= 2, "nvm_transport_tag")
            selected[tag] = (pos, size, data[pos + 12], data[pos + 13])
        pos = end
        count += 1
    require(count == 94 and selected == {17: (0x87, 6, 0x15, 0x11),
                                         27: (0x117, 12, 1, 1)}, "nvm_transport")
    return dict(tags=count, baud_code="11", tag17_prefix="1511", tag27_prefix="0101")


def check_btfm(data):
    # This factory FAT16 image has a trimmed tail. Verify just the selected
    # contiguous file chains and the single LFN entry before each short entry.
    require(len(data) == PINS["btfm"][0] and u16(data, 11) == 4096 and
            data[13] == 4 and u16(data, 14) == 1 and data[16] == 2 and
            u16(data, 17) == 512 and u16(data, 22) == 3, "fat_geometry")
    require(data[0x1000:0x4000] == data[0x4000:0x7000], "fat_copies")

    def member(entry, name, first, length, directory=False):
        raw = data[entry:entry + 32]
        text = raw[1:11] + raw[14:26] + raw[28:32]
        expected = name.encode("utf-16le")
        require(raw[0] == 0x41 and raw[11] == 15 and text.startswith(expected) and
                text[len(expected):len(expected) + 2] in (b"", b"\0\0"), "fat_name")
        require(data[entry + 43] == (16 if directory else 32) and
                struct.unpack_from("<HI", data, entry + 58) == (first, length), "fat_entry")
        last = first + max(1, (length + 16383) // 16384) - 1
        for cluster in range(first, last + 1):
            require(u16(data, 0x1000 + cluster * 2) ==
                    (cluster + 1 if cluster < last else 0xFFFF), "fat_chain")
        start = 0xB000 + (first - 2) * 16384
        require(start + length <= len(data), "fat_bounds")
        return data[start:start + length]

    member(0x7000, "image", 2, 0, True)
    patch = member(0xB0C0, "hmtbtfw20.tlv", 10, PINS["patch"][0])
    version = member(0xB100, "hmtbtfw20.ver", 27, len(BUILD) + 1)
    nvm = member(0xC040, "hmtnv20.bin", 88, PINS["nvm"][0])
    require(version == BUILD + b"\n", "patch_build")
    return dict(build=BUILD.decode(), patch=check_patch(patch), nvm=check_nvm(nvm))


def check_hamilton(data):
    # QTI LoadPatchMaptable. Relate the Hamilton 2.0 key to its two file
    # names rather than accepting strings also used for other board variants.
    def immediate(pc):
        return (u32(data, pc) >> 5) & 65535

    def reference(pc, label):
        page, add = struct.unpack_from("<II", data, pc)
        delta = ((page >> 5) & 0x7FFFF) * 4 + ((page >> 29) & 3)
        if delta & (1 << 20):
            delta -= 1 << 21
        target = (pc & ~4095) + 4096 * delta + ((add >> 10) & 4095)
        require(0 <= target < len(data) and data.startswith(label + b"\0", target), "hal_reference")

    # Repeated 0x0200 lanes, then MOVK inserts product and SoC high word.
    first = u32(data, 0x64E70)
    require(((first >> 22) & 1, (first >> 16) & 63, (first >> 10) & 63) == (0, 7, 32)
            and immediate(0x64E74) == 0x19 and immediate(0x64E78) == 0x4017, "hal_chip")
    reference(0x64EA4, b"hmtbtfw20.tlv")
    reference(0x64ED8, b"hmtnv20.bin")
    reference(0x4FF24, b"kiwi")
    reference(0x4FF38, b"wcn7850")
    reference(0x4FF4C, b"hamilton")
    reference(0x56658, b"hamilton")
    require(immediate(0x566D8) == 7 and immediate(0x80F14) & 255 == 0x11
            and immediate(0x80444) | (immediate(0x80448) << 16) == 3200000, "hal_baud")


def check_codec_fields(data):
    # The stock GKI module is relocatable. Sample immediate fields relative
    # to its .text section, not the load address of a running kernel.
    def field(pc, shift, mask):
        return (u32(data, 0x11AD8 + pc) >> shift) & mask

    require(field(0x51A48, 5, 65535) == 0x100B and field(0x51E84, 5, 65535) == 0x100D,
            "codec_queries")
    standard = field(0x51F50, 12, 511)
    vendor = field(0x51FC4, 12, 511)
    require((standard, vendor) == (2, 5), "codec_widths")
    # The capability loop visits four transport bits. The SCO socket
    # filters the resulting entries by the number of the bit, not its mask.
    transport = field(0x60C80, 10, 4095)
    require(field(0x51C48, 10, 4095) == 4 and transport == 1 and
            field(0x60F7C, 10, 4095) == transport, "codec_transport")
    require(field(0xB460, 5, 65535) == 0x043D and field(0xB464, 5, 65535) == 59,
            "enhanced_setup")
    require(field(0xB7A0, 5, 65535) == 0x0407 and field(0xB7A4, 5, 65535) == 4,
            "add_sco")
    require(struct.unpack_from("<HHBxHHBx", data, 0x66C8 + 0x2830) ==
            (0x0380, 13, 2, 0x03C8, 8, 2), "gki_msbc")
    return dict(gki=GKI.decode(), codec_queries=["100b", "100d"], v2_standard_bytes=standard,
                v2_vendor_bytes=vendor, sco_transport_mask=1 << transport, setup_bytes=59,
                legacy_add_sco_bytes=4)


def check_elf(role, data):
    require(data[:6] == b"\x7fELF\x02\x01" and u16(data, 18) == 183 and
            u16(data, 16) == (3 if role in ("hal10", "hal11") else 1), "elf_kind")

    def contains(*names):
        require(all(name in data for name in names), "elf_evidence")

    if role in ("hal10", "hal11"):
        contains(b"BluetoothHci11sendScoData", b"DataHandler8SendData")
        # Sample the immediate operand at each sendScoData call site.
        pos = 0x49184 if role == "hal10" else 0x9DF0
        require((u32(data, pos) >> 5) & 65535 == 3, "hal_sco_type")
        if role == "hal11":
            contains(b"android.hardware.bluetooth@1.0-impl-qti.so")
            return dict(send_sco_type=3, transport="QTI 1.0")
        contains(b"HciUartTransport5Write", b"HciPacketizer11OnDataReady", b"/dev/ttyHS0",
                 b"HAMILTON_VER_2_0", b"wcn7850", b"hmtbtfw20.tlv", b"hmtnv20.bin")
        check_hamilton(data)
        # Packet type 3 indexes entry 2 of both jump tables.
        require(data[0x34BA8 + 2] == 0 and data[0x34B74 + 2] == 0x23 and
                all((u32(data, pc) >> 5) & 65535 == value for pc, value in
                    ((0x4FB48, 3), (0x4F970, 2), (0x80AF4, 1), (0x80568, 0x11))),
                "hal_sco_packet")
        return dict(send_sco_type=3, header_bytes=3, length_offset=2, uart="ttyHS0",
                    family="Hamilton 2.0", chip_key="4017020000190200", baud=3200000)
    if role in ("hci_uart", "btqca", "bluetooth"):
        contains(b"vermagic=" + GKI + b" ")
        if role == "bluetooth":
            contains(b"hci_read_supported_codecs_v2", b"hci_read_codec_capabilities",
                     b"sco_sock_getsockopt", b"hci_enhanced_setup_sync")
            return check_codec_fields(data)
        contains(b"qca_uart_setup")
        if role == "btqca":
            contains(b"qca/htbtfw%02x.tlv", b"qca/htnv%02x.bin")
            require(b"hmtbtfw" not in data and b"hmtnv" not in data, "gki_firmware_names")
            return dict(gki=GKI.decode(), hamilton_filename_template=False)
        contains(b"h4_recv_pkts", b"qca_recv_pkts", b"hci_recv_frame")
        for offset in (0xF60, 0x2F50):
            require(struct.unpack_from("<BBBBH", data, 0x998 + offset) ==
                    (3, 3, 2, 1, 255), "gki_sco_table")
        return dict(gki=GKI.decode(), sco_header_bytes=3, length_offset=2, table_maxlen=255)
    if role == "btpower":
        contains(b"qcom,wcn6750-bt", b"bt_vreg_info_wcn6750")
        return dict(power_compatible="qcom,wcn6750-bt")
    if role == "geni":
        contains(b"msm_geni_serial_probe", b"qcom,msm-geni-serial-hs", b"ttyHS", b"qcom,wakeup-byte")
        return dict(port_prefix="ttyHS")
    require(role == "slim", "unknown_role")
    contains(b"btfmslim_dai", b"btfm_bt_sco_slim_tx", b"btfm_bt_sco_a2dp_slim_rx",
             b"SCO TX Capture", b"SCO A2DP RX Playback")
    for offset in (0x238, 0x340):
        require(struct.unpack_from("<Q5I", data, 0x40 + offset + 8) ==
                (4, 0x16CA, 8000, 192000, 1, 1), "slim_stream")
    return dict(directions=2, channels=1, formats_mask="4", rates_mask="16ca")


def check_dts(data):
    def node(label, *parts):
        match = re.findall(rb"(?m)^\s*" + re.escape(label) + rb"\s*\{([^{}]*)\}", data)
        require(len(match) == 1 and all(part in match[0] for part in parts), "dts_node")
        require(b'status = "disabled"' not in match[0], "dts_disabled")

    node(b"bluetooth: bt_wcn6750", b'compatible = "qcom,wcn6750-bt"',
         b"qcom,bt-reset-gpio = <0x16b 0x9c 0x00>", b"qcom,bt-sw-ctrl-gpio = <0x16b 0x50 0x00>")
    node(b"qupv3_se10_4uart: qcom,qup_uart@888000", b'compatible = "qcom,msm-geni-serial-hs"',
         b"reg = <0x888000 0x4000>", b"qcom,wakeup-byte = <0xfd>", b'status = "ok"',
         b"interrupts-extended = <0x01 0x00 0x248 0x04 0x16b 0x2b 0x04>")
    node(b"slimbus: btfmslim-driver", b'compatible = "slim217,221"',
         b"qcom,btslimrx-channels = <0x9d 0x9e>", b"qcom,btslimtx-channels = <0x9f 0xa0>")
    require(b'hsuart0 = "/soc/qcom,qupv3_1_geni_se@8c0000/qcom,qup_uart@888000"' in data,
            "dts_alias")
    return dict(uart="0x888000", spi=584, reset_gpio=156, rx_wake_gpio=43,
                slim_rx=[157, 158], slim_tx=[159, 160])


def check_boot(lines):
    observed = [line.split(b": level 4: ", 1)[-1].rstrip() for line in lines]
    expected = (b"version product 00000019 patch 43fb rom 0200 soc 40170200 (rom code 0x20); "
                b"first reset answered",
                b"3200000 bit/s (the version read again there); rampatch hmtbtfw20.tlv "
                b"(266260 bytes, 1096 segments, TLV mode 3); board id 0000; "
                b"NVM hmtnv20.bin (9492 bytes, 40 segments, 94 tags, hci 15 -> 15, baud 11 -> 11,",
                b'build "' + BUILD + b'"')
    require(len(observed) == 3 and observed[0] == expected[0] and
            observed[1].startswith(expected[1]) and observed[2] == expected[2], "boot_evidence")
    return dict(soc="40170200", rom="0200", board="0000", baud=3200000,
                patch="hmtbtfw20.tlv", nvm="hmtnv20.bin", build=BUILD.decode())


def verify(role, data):
    if role == "boot_log":
        return check_boot(data)
    if role == "dts":
        return check_dts(data)
    expected_size, digest = PINS[role]
    require(len(data) == expected_size, "file_size")
    require(hashlib.sha256(data).hexdigest() == digest, "other_build")
    checks = {"btfm": check_btfm, "patch": check_patch, "nvm": check_nvm}
    return checks[role](data) if role in checks else check_elf(role, data)


def synthetic_fat():
    """Sparse metadata only. No controller instructions or real NVM contents."""
    data = bytearray(PINS["btfm"][0])
    struct.pack_into("<HBHBH", data, 11, 4096, 4, 1, 2, 512)
    struct.pack_into("<H", data, 22, 3)

    def entry(offset, name, first, n):
        text = name.encode("utf-16le").ljust(26, b"\0")
        data[offset], data[offset + 11] = 65, 15
        data[offset + 1:offset + 11] = text[:10]
        data[offset + 14:offset + 26] = text[10:22]
        data[offset + 28:offset + 32] = text[22:]
        data[offset + 43] = 32 if n else 16
        struct.pack_into("<HI", data, offset + 58, first, n)
        last = first + max(0, (n - 1) // 16384)
        for i in range(first, last + 1):
            struct.pack_into("<H", data, 4096 + 2 * i, i + 1 if i < last else 65535)

    entry(0x7000, "image", 2, 0)
    entry(0xB0C0, "hmtbtfw20.tlv", 10, 266260)
    entry(0xB100, "hmtbtfw20.ver", 27, len(BUILD) + 1)
    entry(0xC040, "hmtnv20.bin", 88, 9492)
    data[0x4000:0x7000] = data[0x1000:0x4000]
    data[0x6F000:0x6F000 + len(BUILD) + 1] = BUILD + b"\n"
    struct.pack_into("<I10xBxHHH", data, 0x2B000, 1 | (266256 << 8), 3, 25, 512, 0x73F6)
    base = 0x163000
    struct.pack_into("<I", data, base, 2 | (9488 << 8))
    pos = base + 4
    for tag, size in [(101, 119), (17, 6), (102, 114), (27, 12)] + [(103, 1)] * 89:
        struct.pack_into("<HH", data, pos, tag, size)
        pos += 12 + size
    struct.pack_into("<HH", data, pos, 104, base + 9492 - pos - 12)
    struct.pack_into("<BB", data, base + 0x93, 0x15, 0x11)
    struct.pack_into("<BB", data, base + 0x123, 1, 1)
    return data


def self_test():
    def rejected(check, sample, why):
        try:
            check(sample)
        except Mismatch as error:
            require(str(error) == why, "wrong_rejection")
        else:
            raise Mismatch("missed_rejection")

    data = synthetic_fat()
    require(check_btfm(data)["nvm"]["tags"] == 94, "fixture_nvm")
    rejected(lambda d: verify("btfm", d), data, "other_build")
    rejected(check_btfm, data[:-1], "fat_geometry")
    for pos, why in ((0xB0C1, "fat_name"), (0xB0E0 + 26, "fat_entry"),
                     (0x2B001, "patch_length"), (0x2B012, "patch_variant"),
                     (0x6F000, "patch_build"), (0x163001, "nvm_length"),
                     (0x163094, "nvm_transport"), (0x163124, "nvm_transport")):
        data[pos] ^= 1
        rejected(check_btfm, data, why)
        data[pos] ^= 1
    data[0x1014] ^= 1
    rejected(check_btfm, data, "fat_copies")
    data[0x4014] ^= 1
    rejected(check_btfm, data, "fat_chain")
    tags = data[0x163000:0x165514]
    struct.pack_into("<H", tags, 6, 65535)
    rejected(check_nvm, tags, "nvm_bounds")
    tags = data[0x163000:0x165514]
    struct.pack_into("<H", tags, 0x99, 17)
    rejected(check_nvm, tags, "nvm_transport_tag")

    # Model the two H4 tables without carrying executable code or an ELF file.
    h4 = bytearray(PINS["hci_uart"][0])
    h4[:6] = b"\x7fELF\x02\x01"
    struct.pack_into("<HH", h4, 16, 1, 183)
    markers = (b"vermagic=" + GKI +
               b" qca_uart_setup h4_recv_pkts qca_recv_pkts hci_recv_frame")
    h4[96:96 + len(markers)] = markers
    for offset in (0x18F8, 0x38E8):
        struct.pack_into("<BBBBH", h4, offset, 3, 3, 2, 1, 255)
    check_elf("hci_uart", h4)
    for offset in (0x18F8, 0x38E8):
        for index in range(6):
            h4[offset + index] ^= 1
            rejected(lambda d: check_elf("hci_uart", d), h4, "gki_sco_table")
            h4[offset + index] ^= 1
    # Populate scalar operands alone. No opcodes or vendor code are needed.
    codec = bytearray(PINS["bluetooth"][0])
    fields = ((0x51A48, 5, 0x100B, "codec_queries"), (0x51E84, 5, 0x100D, "codec_queries"),
              (0x51F50, 12, 2, "codec_widths"), (0x51FC4, 12, 5, "codec_widths"),
              (0x51C48, 10, 4, "codec_transport"), (0x60C80, 10, 1, "codec_transport"),
              (0x60F7C, 10, 1, "codec_transport"), (0xB460, 5, 0x043D, "enhanced_setup"),
              (0xB464, 5, 59, "enhanced_setup"), (0xB7A0, 5, 0x0407, "add_sco"),
              (0xB7A4, 5, 4, "add_sco"))
    for pc, shift, value, _ in fields:
        struct.pack_into("<I", codec, 0x11AD8 + pc, value << shift)
    struct.pack_into("<HHBxHHBx", codec, 0x8EF8, 0x0380, 13, 2, 0x03C8, 8, 2)
    check_codec_fields(codec)
    for pc, shift, value, reason in fields:
        struct.pack_into("<I", codec, 0x11AD8 + pc, 0)
        rejected(check_codec_fields, codec, reason)
        struct.pack_into("<I", codec, 0x11AD8 + pc, value << shift)
    codec[0x8EF8] ^= 1
    rejected(check_codec_fields, codec, "gki_msbc")
    rejected(check_boot, [b"codec self check: canned reply"], "boot_evidence")
    rejected(check_dts, b'compatible = "qcom,wcn6750-bt"', "dts_node")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true", help="in-memory synthetic cases only")
    roles = {"btfm": "BTFM.bin", "patch": "hmtbtfw20.tlv", "nvm": "hmtnv20.bin",
             "dts": "live-fdt.dts", "boot_log": "bt-fix-run4-xnu.log",
             "hal10": "android.hardware.bluetooth@1.0-impl-qti.so",
             "hal11": "android.hardware.bluetooth@1.1-impl-qti.so",
             "slim": "bt_fm_slim.ko", "btpower": "btpower.ko", "geni": "msm_geni_serial.ko",
             "hci_uart": "hci_uart.ko", "btqca": "btqca.ko", "bluetooth": "bluetooth.ko"}
    for role, filename in roles.items():
        parser.add_argument("--" + role.replace("_", "-"), metavar="FILE", help=filename)
    args = parser.parse_args()
    if not args.self_test and not any(getattr(args, role) for role in roles):
        parser.error("select --self-test or provide a file")
    result = {}
    current = "self_test"
    try:
        if args.self_test:
            self_test()
            result["self_test"] = "passed"
        for current in roles:
            path = getattr(args, current)
            if path is not None:
                result[current] = verify(current, read_file(current, path))
    except (Mismatch, OSError) as error:
        reason = str(error) if isinstance(error, Mismatch) else "read_error"
        print(json.dumps({"role": current, "rejected": reason}), file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
