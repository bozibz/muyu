#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inspect explicitly supplied MUYU OS4.0.4.0 HFP artifacts offline. No audio or log input."""

import argparse
import hashlib
import io
import json
import lzma
import os
import stat
import struct
import sys
import zipfile


FILES = {
    "jni": ("libbluetooth_jni.so", "b507aab32133057b23eccc92dde0e5f92805a650c3aec855b7ce306db579f213"),
    "apk": ("Bluetooth.apk", "51fc5d0992a10d7b999e29312f613fc97fa7fb26989ea57d5d104161d695f78f"),
    "system_ext": ("system_ext/etc/build.prop", "1b6422f4ea17a411859885d377369eb25879654ce01f3ffe45958b494b546375"),
    "product": ("product/etc/build.prop", "97580e25294df34ac3a0a21edec2228b438ec0b5e84834905d1dcd4b3ca078b1"),
}
BUILD_ID = "5a0b3529dcc6c389fef7a369a07b86f3"
LIMIT = 20 * 1024 * 1024
# Android's aligned in-memory structures, not serialized HCI commands.
PARAMS = struct.Struct("<II BxHH BxHH HH II BxHH BxHH HH 8B HH BB2x")
# Air coding format, unmodified PCM bytes/s, latency (ms), packet types, retransmission effort.
PROFILES = (
    (2, 16000, 0xFFFF, 0x0007, 0),
    (2, 16000, 7, 0x03BF, 1),
    (2, 16000, 10, 0x03BF, 1),
    (2, 16000, 12, 0x03BF, 2),
    (5, 32000, 8, 0x03C8, 2),
    (5, 32000, 13, 0x0388, 2),
    (6, 64000, 8, 0x03C8, 2),
    (6, 64000, 13, 0x0380, 2),
)


class Mismatch(ValueError):
    """Error code containing no path or untrusted text."""


def require(ok, why):
    if not ok:
        raise Mismatch(why)


def read_file(path):
    before = os.lstat(path)
    require(stat.S_ISREG(before.st_mode) and 0 < before.st_size <= LIMIT, "not_regular_or_size")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as src:
        actual = os.fstat(fd)
        require(stat.S_ISREG(actual.st_mode) and os.path.samestat(actual, before), "changed")
        data = src.read(LIMIT + 1)
        require(len(data) == before.st_size, "changed")
        return data


def u32(buf, offset):
    return struct.unpack_from("<I", buf, offset)[0]


def check_props(key, data):
    # Never export build fingerprints or arbitrary system properties.
    props = {}
    for raw in data.splitlines():
        name, eq, value = raw.partition(b"=")
        if eq and name.startswith((b"bluetooth.profile.hfp.", b"bluetooth.hfp.")):
            require(name not in props, "duplicate_property")
            props[name] = value.strip()
    require(props.get(b"bluetooth.profile.hfp.ag.enabled") == b"true", "ag_property")
    for name in (b"bluetooth.profile.hfp.hf.enabled", b"bluetooth.hfp.software_datapath.enabled",
                 b"bluetooth.hfp.swb.supported"):
        require(name not in props, "changed_hfp_policy")
    if key == "system_ext":
        require(props.get(b"bluetooth.hfp.codec_aptx_voice.enabled") == b"true", "aptx_property")
    return dict(ag=True, hf_property_present=False, software_path_property_present=False,
                swb_property_present=False, aptx_voice_property=key == "system_ext")


def check_apk(data):
    with zipfile.ZipFile(io.BytesIO(data)) as apk:
        info = apk.getinfo("classes.dex")
        require(info.file_size == 9484788, "dex_size")
        dex = apk.read(info)
    require(dex[:8] == b"dex\n039\0" and u32(dex, 32) == len(dex), "dex_header")

    def target(code, offset, label):
        # Resolve a single invoke's method_id and string_id in this pinned DEX.
        require(offset + 3 <= u32(dex, code + 12), "dex_code")
        pc = code + 16 + 2 * offset
        require(0x6E <= dex[pc] <= 0x72, "dex_invoke")
        method = struct.unpack_from("<H", dex, pc + 2)[0]
        require(method < u32(dex, 88), "dex_method")
        index = u32(dex, u32(dex, 92) + 8 * method + 4)
        require(index < u32(dex, 56), "dex_string")
        name = u32(dex, u32(dex, 60) + 4 * index)
        require(dex[name] == len(label) and dex[name+1:name+2+len(label)] == label+b"\0",
                "dex_target")

    target(0x307EDC, 0, b"isProfileHfpAgEnabled")
    target(0x31CEA0, 0, b"isProfileHfpHfEnabled")
    target(0x30A7F0, 0x36, b"isScoManagedByAudioEnabled")
    target(0x30A7F0, 0x6B, b"isScoAcceptable")
    target(0x30358C, 4, b"connectAudioNative")
    target(0x303640, 4, b"enableSwbNative")
    return dict(profile_gates=2, audio_policy_checks=2, native_audio_calls=2)


def check_templates(data):
    require(len(data) == 8 * PARAMS.size, "parameter_table_size")
    for fields, (air, pcm, latency, mask, effort) in zip(PARAMS.iter_unpack(data), PROFILES):
        require(fields[:8] == (8000, 8000, air, 0, 0, air, 0, 0), "air")
        require(fields[8:12] == (60, 60, pcm, pcm), "frame_or_pcm_rate")
        require(fields[12:20] == (4, 0, 0, 4, 0, 0, 16, 16), "pcm")
        require(fields[20:28] == (2, 2, 0, 0, 1, 1, 0, 0), "format_or_path")
        require(fields[28:31] == (latency, mask, effort), "link_profile")


def immediate(data, pc):
    # Unsigned immediate from an AArch64 MOVZ Wd, #imm16.
    word = u32(data, pc)
    require(word >> 21 == 0x294, "constant_instruction")
    return (word >> 5) & 65535


def check_serializer(data, pc, first):
    # The four bytes of the two codec-frame-size fields are LDRB/STRB pairs.
    for i in range(4):
        load, store = struct.unpack_from("<II", data, pc + i * 8)
        require(load >> 22 == 0xE5 and store >> 22 == 0xE4, "frame_size_copy")
        require((load >> 5) & 31 == 19 and (store >> 5) & 31 == 0 and
                load & 31 == store & 31, "serializer_register")
        require((load >> 10) & 4095 == 20 + i and (store >> 10) & 4095 == first+i,
                "frame_size_placement")


def check_jni(data):
    require(data[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<HH", data, 16) == (3, 183),
            "elf_header")
    require(data[0x354:0x368] == b"GNU\0" + bytes.fromhex(BUILD_ID), "build_id")
    # The digest check happens before any decompression or fixed-offset reads.
    symbols = lzma.decompress(data[0xF0CB45:0xF0CB45+0x76228])
    for name in (b"bta_ag_at_hfp_cback", b"bta_ag_parse_bac", b"bta_ag_send_bcs",
                 b"bta_ag_codec_negotiate", b"esco_parameters_for_codec", b"BTM_CreateSco",
                 b"btm_send_connect_request", b"btm_esco_conn_rsp", b"btm_route_sco_data"):
        require(name in symbols, "profile_symbol")
    check_templates(data[0x147294:0x147494])
    require(struct.unpack_from("<5H", data, 0x147594) == (0x3B8, 0x380, 0x380, 0, 0x380),
            "restricted_masks")
    require(struct.unpack_from("<5H", data, 0x12DC34) == (1, 1, 2, 0, 3), "codec_id_table")
    require(data[0x124DA4:0x124DA8] == bytes((8, 56, 200, 248)), "h2_sequence")
    require(immediate(data, 0x49DC44) == 5000, "negotiation_timer")
    require(immediate(data, 0xA94E1C) == 240, "msbc_input")
    require((immediate(data, 0xAABC9C), immediate(data, 0xAABCA0)) == (7500, 32000),
            "lc3_interval_rate")
    require((immediate(data, 0xAABD64), immediate(data, 0xAABDB4)) == (58, 480), "lc3_frame")
    for pos, op, length in ((0xB043C0, 0x43D, 59), (0xB045F8, 0x43E, 63)):
        require((immediate(data, pos), immediate(data, pos+8)) == (op, length), "hci_command")
    check_serializer(data, 0xB04470, 0x1F)
    check_serializer(data, 0xB046D0, 0x23)
    return dict(build_id=BUILD_ID, templates=8, template_frame_bytes=60,
                enhanced_parameter_lengths=[59, 63], msbc_pcm_bytes=240, lc3_pcm_bytes=480,
                negotiation_timer_ms=5000)


def verify(key, data):
    require(hashlib.sha256(data).hexdigest() == FILES[key][1], "different_release_or_content")
    if key == "jni":
        return check_jni(data)
    if key == "apk":
        return check_apk(data)
    return check_props(key, data)


def self_test():
    def reject(fn, *args):
        try:
            fn(*args)
        except Mismatch:
            return
        raise Mismatch("negative_test")

    props = b"bluetooth.profile.hfp.ag.enabled=true\n"
    check_props("product", props)
    reject(check_props, "system_ext", props)
    reject(check_props, "product", props + props)
    reject(check_props, "product", props + b"bluetooth.profile.hfp.hf.enabled=true\n")
    reject(verify, "product", props)
    # Independent field packing tests layout, endianness and stride.
    data = bytearray(512)
    for i, (air, pcm, latency, mask, effort) in enumerate(PROFILES):
        offset = i * 64
        struct.pack_into("<II", data, offset, 8000, 8000)
        data[offset+8] = data[offset+14] = air
        struct.pack_into("<HHII", data, offset+20, 60, 60, pcm, pcm)
        data[offset+32] = data[offset+38] = 4
        struct.pack_into("<HHBB", data, offset+44, 16, 16, 2, 2)
        struct.pack_into("<HHHHB", data, offset+52, 257, 0, latency, mask, effort)
    check_templates(data)
    reject(check_templates, data[:-1])
    for pos in (0, 8, 20, 24, 32, 44, 48, 52, 56, 58, 60, 4*64+22, 6*64+28, 7*64+58):
        data[pos] ^= 1
        reject(check_templates, data)
        data[pos] ^= 1
    reject(immediate, bytes(4), 0)
    reject(check_serializer, bytes(32), 0, 0x1F)


class Options(argparse.ArgumentParser):
    def error(self, message):
        self.print_usage(sys.stderr)
        self.exit(2, "Invalid arguments. See --help.\n")


def main():
    parser = Options(description=__doc__, allow_abbrev=False)
    parser.add_argument("--self-test", action="store_true", help="synthetic checks, default without files")
    for key, (label, _) in FILES.items():
        parser.add_argument("--" + key.replace("_", "-"), metavar="FILE", help=label)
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
        except (OSError, ValueError, IndexError, KeyError, struct.error, zipfile.BadZipFile, lzma.LZMAError):
            ok = False
            report[key] = {"error": "unreadable"}
    print(json.dumps({"ok": ok, "checks": report}, sort_keys=True))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
