#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check explicit MUYU OS4.0.4.0 voice-processing artifacts. No audio input or playback."""

import argparse
import hashlib
import json
import math
import os
import re
import stat
import struct
import sys
import xml.etree.ElementTree as ET


import muyu_acdb as acdb


FILES = {
    "kv": ("odm/etc/usecaseKvManager.xml", "b6f5610d1f5d572f6428dc4969a5dcdcd0f6a4469d0115da9c4d7c19bae0b556"),
    "effects": ("sku_cliffs/audio_effects.xml", "71cadc35fdcc288849e44411e6cc869fd143f6e3ab14fbd1121ba2cbc17daf2d"),
    "system_effects": ("system/etc/audio_effects.xml", "26b54895f82ece727f871568e6099a6e890e63125e3549b1eb61e91e6f4c2c9b"),
    "props": ("vendor/build.prop", "b2654ae791b974060ad2f24e1166e58da44683abf4850acd0ec434c0d970333d"),
    "rm": ("resourcemanager_cliffs_mtp.xml", "70875d349fed4159b8f8462bfac57ae1c52822b768d1ff1f021af97b50a4c865"),
    "policy": ("sku_cliffs_qssi/audio_policy_configuration.xml", "e3305bdc763ffb509357733e65e4a49bb6e935958cd156a54d2ba075e4317ccf"),
    "mixer": ("mixer_paths_overlay_static.xml", "a537dde878131043528da4c0e32017ed5c29a40a327583af000560f761883dca"),
    "hal": ("audio.primary.pineapple.so", "f18edc06b9a42f505995e9f2fd89ff893f6621d71b5fb19719c60e0bdf513305"),
    "pal": ("libar-pal.so", "21e459de403f971d51c2753d0c3c843b8bbc53e08da28068c64837fd57b13f7e"),
    "qcom": ("libqcomvoiceprocessing.so", "496a0f04617cd896c9757d87ae8bb141e45b93d7db0f14dc4f4ec1965463fb3b"),
    "acdb": ("Forte_acdb_cal.acdb", "2bcae6eeab2edb2b59f641ec4bfe7409cb33ad63ffb57b27e3da121c657fb2cf"),
    "hdr_agc": ("RPP_InputAGC_config.txt", "6c67fb25d931dd7f471f6b14fb668d7f9701a8529f528476042c471654d91d21"),
    "hdr_input": ("RPP_InputCompressor_config.txt", "b7b4473e290bc01701b569ec893c41546d1448544030f3969d770d390d29e2e9"),
    "hdr_output": ("RPP_OutputCompressor_config.txt", "811e8485d35c87ce4666c2474bbdd3700e108a4f175f5a5e4177ad7a16429731"),
    "hdr_hpf": ("RPP_BiquadHPF_config.txt", "877437146e036c12a1130c3b5f24d7306ee0f71ea215f469f75ebccff875b994"),
    "hdr_control": ("RPP_HDR.txt", "45f6087c1384d5434f17f6bd09613c493a1958f273de6b9e42e11bc5d4689c49"),
    "hdr_limiter": ("RPP_Limiter_config.txt", "6b466d698abdd9823bcfc5ba7f8d7f858ccbc6d6512b36726bbf74c642307a53"),
}
BUILD_IDS = {"hal": "4d90f9283b49cb714fe385414b7051f6", "pal": "d2acbcbd796a13cce0f1705b7156a831",
             "qcom": "bdc40de60d794701d7f121c652fe4677"}
LIMIT = 8 * 1024 * 1024
DSP = {
    "ans": "c710afc4a2e0c9e521b3fbd321e2d06fcbf29b568fef79e402f2648a34d14573",
    "ffecns": "6b241795600e47ad80ddb7c38addc30279a6b6e1977c44177ded7876d2605646",
    "fluence_bs": "1b4f9e5a3362ecfba3a3386fe83d967c0a9929794eadf8df6fe38692d99f64c0",
    "fluence_ef": "562955744c9370473938dc8a26cedd0c65ccfadb028a8f5ddf1bdbbe07207679",
    "fluence_nn": "2e4a7e477b2935eb6ef17ef85968a5e8883e5f589f14c708677df5702df325ad",
    "fluence_pro_vc": "a6c5973aa5a9fa2a52d2b1f63305e047a43f1e7062b3e9909feb2c6f9ca8695a",
    "fluence_pro_vr": "692d2d8421a82411999a53453a2702b84ffa2275d4c3ddf80f7658b451691c67",
    "mm_fluence_sb": "3284a88554a25bede94d39067d83749438a77347c202228faebe53d592bd329c",
    "sm_fluence_sb": "23214dc3fb652133dbeb3bdc005160db39ac01ff19299f30c6d4478aa660011e",
    "smecns_v2": "1f1c654a96de25742e36e947f6657da4cbed96a04b84d798ccda5cea4a1f12ef",
}


class Mismatch(ValueError):
    pass


def require(condition, label):
    if not condition:
        raise Mismatch(label)


def read_file(path):
    initial = os.lstat(path)
    require(stat.S_ISREG(initial.st_mode) and 0 < initial.st_size <= LIMIT, "not_regular_or_size")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW | os.O_CLOEXEC)
    with os.fdopen(fd, "rb") as stream:
        actual = os.fstat(fd)
        require(stat.S_ISREG(actual.st_mode) and os.path.samestat(initial, actual), "changed")
        data = stream.read(LIMIT+1)
        require(len(data) == initial.st_size, "changed")
        return data


def one(elements):
    matches = list(elements)
    require(len(matches) == 1, "missing_or_multiple")
    return matches[0]


def effects(data, system):
    root = ET.fromstring(data)
    libs = {x.get("name"): x.get("path") for x in root.findall("{*}libraries/{*}library")}
    linked = {x.get("name"): libs.get(x.get("library")) for x in root.findall("{*}effects/{*}effect")}
    streams = [(s.get("type"), [a.get("effect") for a in s.findall("{*}apply")])
               for s in root.findall("{*}preprocess/{*}stream")]
    if system:
        require(not streams and "libaudiopreprocessing.so" not in libs.values()
                and all(x not in linked for x in ("aec", "ns", "agc")), "system_effects")
    else:
        require(streams == [("voice_communication", ["aec", "ns"])] and
                all(linked.get(x) == "libqcomvoiceprocessing.so" for x in ("aec", "ns"))
                and "agc" not in linked, "vendor_effects")
    return dict(preprocess=streams, agc_registered="agc" in linked)


def resources(data):
    root = ET.fromstring(data)
    devices = root.findall("device_profile/*")
    def device(name):
        return one(x for x in devices if x.findtext("id") == "PAL_DEVICE_" + name)
    def stream(dev, name):
        return one(x for x in dev.findall("usecase") if x.findtext("name") == "PAL_STREAM_" + name)
    def shape(dev):
        return tuple(dev.findtext(key) for key in ("channels", "bit_width", "samplerate"))

    speaker, handset = device("IN_SPEAKER_MIC"), device("IN_HANDSET_MIC")
    for dev in (speaker, handset):
        require(shape(dev) == ("2", "16", "48000") and dev.findtext("ec_enable") == "0"
                and dev.findtext("back_end_name") == "CODEC_DMA-LPAIF_RXTX-TX-3", "mic_defaults")
    tx = stream(speaker, "VOIP_TX")
    require(tx.findtext("channels") == "3" and tx.findtext("ec_enable") == "1"
            and tx.findtext("snd_device_name") == "speaker-tmic-multi", "voip_tx")
    overrides = {c.get("key"): (c.findtext("channels"), c.findtext("ec_enable"))
                 for c in tx.findall("custom-config")}
    require(overrides == {"game_mode": ("3", "0"), "voip_remote_record_single": ("4", "0"),
                          "voip_remote_record_multi": ("3", "0"), "voip_remote_record_vpnr": ("4", "0"),
                          "voip_remote_record_surround": ("3", "0")}, "voip_overrides")
    require(stream(speaker, "VOICE_CALL").findtext("ec_enable") == "1" and
            stream(handset, "VOIP_TX").findtext("ec_enable") is None, "ec_scope")
    require(shape(device("IN_ECHO_REF")) == ("1", "16", "48000") and
            device("IN_ECHO_REF").findtext("back_end_name") == "PCM_DUMMY-TX-0" and
            shape(device("IN_EXT_EC_REF")) == ("4", "32", "96000") and
            device("OUT_SPEAKER").findtext("ext_ec_ref_enabled") == "0", "reference_ports")
    voip = one(v for v in root.findall("in_streams/in_stream") if v.findtext("name") == "PAL_STREAM_VOIP_TX")
    require([e.text for e in voip.findall("policies/ec_ref/disabled_stream")] == ["PAL_STREAM_GENERIC"],
            "reference_exclusions")
    return dict(ordinary_mics=2, speaker_voip_mics=3, ec_disabled_overrides=len(overrides),
                echo_ref_rate=48000, external_speaker_ref=False)


def policy(data):
    root = ET.fromstring(data)
    for tag, attr, port, rates in (("mixPort", "name", "voip_tx", "8000 16000 32000 48000"),
                                   ("devicePort", "tagName", "Echo Reference", "48000")):
        node = one(x for x in root.iter(tag) if x.get(attr) == port)
        profile = one(node.findall("profile"))
        require(profile.get("samplingRates") == rates and profile.get("format") == "AUDIO_FORMAT_PCM_16_BIT"
                and profile.get("channelMasks") == "AUDIO_CHANNEL_IN_MONO", "profile")
    for name, wanted in (("primary input", True), ("voip_tx", False)):
        route = one(x for x in root.iter("route") if x.get("sink") == name)
        require(("Echo Reference" in route.get("sources", "").split(",")) == wanted, "echo_route")
    return dict(voip_rates=[8000, 16000, 32000, 48000], echo_port="primary input")


def mixer(data):
    root = ET.fromstring(data)
    for name, channels in (("handset-dmic-endfire", [(2, 4, 1), (5, 8, 3)]),
                           ("speaker-tmic-multi", [(2, 9, 4), (3, 4, 1), (4, 5, 2)])):
        path = one(x for x in root.findall("path") if x.get("name") == name)
        ctl = {x.get("name"): x.get("value") for x in path.findall("ctl")}
        for dec, swr, adc in channels:
            require(ctl.get(f"TX SMIC MUX{dec}") == f"SWR_MIC{swr}" and
                    ctl.get(f"ADC{adc} Volume") == "8" and
                    ctl.get(f"TX_AIF1_CAP Mixer DEC{dec}") == "1", "mixer_route")
    return dict(handset_dec=[2, 5], speaker_voip_dec=[2, 3, 4], adc_control=8)


def check_hdr(key, data):
    fields = {}
    for raw in data.decode("ascii").splitlines():
        value, sep, label = raw.partition("#")
        label = label.strip()
        require(sep and label and label not in fields, "hdr_fields")
        values = [float(v) for v in value.strip().rstrip(",").split(",")]
        require(all(map(math.isfinite, values)), "hdr_nonfinite")
        fields[label] = values[0] if len(values) == 1 else values
    if key == "hdr_hpf":
        require(fields.get("Enable") == 1 and len(fields.get("num", [])) == 9 and
                len(fields.get("den", [])) == 6, "hdr_shape")
        num, den = fields["num"][:3], fields["den"][:2]
        require(num * 3 == fields["num"] and den * 3 == fields["den"], "hdr_shared")
        require(abs(den[1]) < 1 and 1 + den[1] > abs(den[0]), "hpf_poles")
        return dict(profile="HDR", repeated_sets=3, numerator=num, denominator_tail=den)
    if key in ("hdr_input", "hdr_output"):
        require(len(fields) == 11 and all(fields.get(k) == v for k, v in
                {"Enable": 1, "dryWetFactor": 1, "kneeWidthdB": 3, "attack1Ms": 0, "startGaindB": 6}.items()),
                "compressor")
        expected = (4.948052, -24.15584, 7.077922) if key == "hdr_input" else (10.31493, -15, 8.506494)
        require(tuple(fields.get(k) for k in ("ratio", "thresholddB", "makeupdB")) == expected, "ratio")
        return dict(profile="HDR", fields_checked=len(fields), values=fields)
    if key == "hdr_control":
        require(fields == dict(gain_comp=30, gain_makeup=-14, up_trans=10, dn_trans=200,
                               hangover=200, threshold=-1), "hdr_control")
        return dict(profile="HDR", fields_checked=len(fields), raw=fields)
    expected = ({"Enable": 1, "targetLeveldB": -18, "attackdBPerSec": 40, "releasedBPerSec": 0.1,
                 "startGaindB": 6, "maxBoostdB": 21.2987, "maxAttenuationdB": 0,
                 "distanceSensitivity": 6, "minLevelForAdaptationdB": -29.76623}
                if key == "hdr_agc" else
                {"Enable": 1, "LinkGains": 1, "LookaheadMs": 20, "ThresholddExcursiondB_LT": -1,
                 "ThresholddExcursiondB_RB": -1, "ThresholddVoltagedB": -1.363636})
    require(all(fields.get(k) == v for k, v in expected.items()), "hdr_parameters")
    return dict(profile="HDR", fields_checked=len(expected), values=fields)


def hdr_folders(root):
    """Camera and orientation names are literal on this build."""
    require(stat.S_ISDIR(os.lstat(root).st_mode), "hdr_root")
    summary, count = {}, 0
    for camera in ("none", "main", "selfie"):
        for orientation in ("pt", "ls", "inv_pt", "inv_ls"):
            folder = os.path.join(root, camera + "_" + orientation)
            require(stat.S_ISDIR(os.lstat(folder).st_mode), "hdr_group")
            for key, (name, _) in FILES.items():
                if key.startswith("hdr_"):
                    values = verify(key, read_file(os.path.join(folder, name)))
                    require(values == summary.setdefault(key, values), "variant_changed")
                    count += 1
    require(count == 72, "hdr_count")
    return dict(files=count, groups=12, common=summary, runtime_verified=False)


def binary(key, data):
    require(data[:6] == b"\x7fELF\x02\x01" and struct.unpack_from("<HH", data, 16) == (3, 183)
            and data[0x304:0x318] == b"GNU\0" + bytes.fromhex(BUILD_IDS[key]), "elf_version")
    if key == "hal":
        require(b"pal_add_remove_effect\0" in data and b"addRemoveAudioEffect" in data
                and b"Enabling ECNS" in data, "hal_hooks")
        # AArch64 CMP W8, #imm12 at the input source check.
        gate = struct.unpack_from("<I", data, 0xCC634)[0]
        require(gate & 0xFFC003FF == 0x7100011F and (gate >> 10) & 4095 == 7, "source_gate")
    elif key == "pal":
        require(struct.unpack_from("<3I", data, 0xB7CBC) == (14, 15, 12) and
                b"echoReference\0" in data and b"getEcRefStatus" in data, "session_selector")
        jumps = struct.unpack_from("<4H", data, 0xB1F24 + 12*2)
        require([0x331454 + 4*n for n in jumps] == [0x3316F8, 0x331468, 0x33170C, 0x331720],
                "tag_switch")
    else:
        require(b"Noise Suppression\0" in data and b"qcom_product_aec_descriptor\0" in data,
                "qcom_descriptors")
    return dict(build_id=BUILD_IDS[key])


def dsp_name(data):
    digest = hashlib.sha256(data).hexdigest()
    name = one(k for k, sha in DSP.items() if sha == digest)
    require(data[:6] == b"\x7fELF\x01\x01" and struct.unpack_from("<HH", data, 16) == (3, 164),
            "hexagon_elf")
    require(data[0x100C:0x1070].startswith(("lib.ver.1.0.0." + name + "_module").encode()),
            "dsp_note")
    # Only inspect public CAPI entry points. No library loading.
    sections = struct.unpack_from("<I", data, 32)[0]
    def section(i):
        off, length = struct.unpack_from("<II", data, sections + 40*i + 16)
        return data[off:off+length]
    strings = section(3)
    exports = {strings[j:strings.index(b"\0", j)] for j, value, size, info, _, index in
               struct.iter_unpack("<IIIBBH", section(2)) if value and size and info & 15 == 2 and index}
    for capi in ([name, "fluence_nn_ns"] if name == "fluence_nn" else [name]):
        for suffix in ("_init", "_get_static_properties"):
            require(("capi_" + capi + suffix).encode() in exports, "dsp_exports")
    return name


VOIP_CONFIG = {
    "default": 0x0d, "dual-mic": 0x0d, "quad-mic": 5, "nn-sm": 0x10,
    "game_mode": 0x500, "voip_remote_record_single": 0x800, "voip_remote_record_multi": 0x900,
    "voip_remote_record_surround": 0xa00, "voip_remote_record_vpnr": 0x2000,
}


def voice_keys(data):
    root = ET.fromstring(data)
    names = {}
    groups = root.findall(".//devicepp[@id='PAL_DEVICE_IN_SPEAKER_MIC']/keys_and_values")
    for group in groups:
        if group.get("StreamType") != "PAL_STREAM_VOIP_TX":
            continue
        name = group.get("CustomConfig", "default")
        pairs = [(int(e.get("key"), 16), int(e.get("value"), 16)) for e in group.findall("graph_kv")]
        require(name in VOIP_CONFIG and name not in names, "custom_key")
        require(len(pairs) == 2 and dict(pairs) == {0xa3000000: 0xa3000001,
                0xad000000: 0xad000000 + VOIP_CONFIG[name]}, "custom_effect")
        names[name] = f"{dict(pairs)[0xad000000]:08x}"
    require(names.keys() == VOIP_CONFIG.keys(), "custom_count")
    for path, key, value in (("stream[@type='PAL_STREAM_VOIP_TX']", 0xb1000000, 0xb1000004),
                             ("device[@id='PAL_DEVICE_OUT_SPEAKER']", 0xa2000000, 0xa2000001),
                             ("device[@id='PAL_DEVICE_IN_SPEAKER_MIC']", 0xa3000000, 0xa3000001)):
        group = one(row for row in root.findall(".//" + path + "/keys_and_values") if not row.attrib)
        kv = one(group.findall("graph_kv"))
        require(int(kv.get("key"), 16) == key and int(kv.get("value"), 16) == value, "endpoint_keys")
    return {"speaker_voip_tx": names, "active_graph_verified": False}


def resolve_voice(parts):
    # Look up the standalone TX and TX-with-speaker dependency chains separately.
    graphs = {}
    for values, off in acdb.graph_entries(parts):
        if values.get(0xa3000000) != 0xa3000001 or values.get(0xb1000000) != 0xb1000004:
            continue
        if set(values) not in ({0xa3000000, 0xad000000, 0xb1000000},
                               {0xa2000000, 0xa3000000, 0xad000000, 0xb1000000}):
            continue
        if values.get(0xa2000000, 0xa2000001) != 0xa2000001:
            continue
        key = values[0xad000000] - 0xad000000, 0xa2000000 in values
        require(key not in graphs, "duplicate_tx_graph")
        graphs[key] = acdb.dependency_chain(parts, off)
    return graphs


def check_voip_graphs(data):
    parts = acdb.sections(data)
    graphs = resolve_voice(parts)
    owner = acdb.modules(parts)
    aliases = dict(acdb.aliases(parts))
    # The low 16 bits of the processing key, subgraph, module, instance,
    # label, count and aggregate size of module-specific initial parameters.
    variants = [
        (5, 0x0d, 0x07001034, 0x4055, "Pro", 11, 1760),
        (7, 0x36, 0x07001031, 0x412f, "SMECNS", 11, 588),
        (13, 0xe1, 0x1000ff50, 0x4b3c, "Endfire", 18, 1544),
        (16, 0x144, 0x070010a3, 0x4874, "NN_SM", 33, 1707),
    ]
    dma_sg = 0xb0000003
    selected = {0xb0000000 + row[1] for row in variants}
    custom = {0x500: 0x1ae, 0x800: 0x207, 0x900: 0x209, 0xa00: 0x20a, 0x2000: 0x20b}
    tables = acdb.unkeyed(parts, owner, selected | {dma_sg} | {0xb0000000 + v for v in custom.values()})
    dma = acdb.tagged(parts, owner, dma_sg, 0xc0000005, 0xa9000000)
    require(set(dma) == {1, 2, 3, 4}, "dma_tag")
    masks = []
    for k, expected in enumerate((4, 6, 14, 30), 1):
        body = dma[k][0x07001024, 0x43ad, 0x08001063]
        require(struct.unpack("<III", body) == (1, 4, expected), "dma_selection")
        masks.append(expected)
    fmt = tables[dma_sg][0x07001024, 0x43ad, 0x08001017]
    require(struct.unpack("<IHHI", fmt) == (48000, 16, 1, 1), "initial_tx_format")
    info = {}
    for i, (variant, low, mid, iid, label, count, size) in enumerate(variants):
        sg = 0xb0000000 + low
        require(graphs[variant, False] == [0xb000000c, sg, dma_sg], "tx_chain")
        prefix = [0xb000000c] if variant == 16 else []
        require(graphs[variant, True] == prefix + [sg, 0xb0000002], "reference_chain")
        keys = [(0xa3000000, 0xa3000001), (0xad000000, 0xad000000 + variant),
                (0xb1000000, 0xb1000004)]
        for alias_id in (91+i, 175+i):
            name = aliases[tuple(keys)]
            require(name.startswith(f"{alias_id} | ".encode()) and
                    f"Voip_Fluence_{label}_StreamTX_Voip_Tx".encode() in name, "voice_name")
            keys.insert(0, (0xa2000000, 0xa2000001))
        initial = {p: body for (m, inst, p), body in tables[sg].items() if (m, inst) == (mid, iid)}
        require(len(initial) == count and sum(map(len, initial.values())) == size, "payload_sizes")
        row = dict(tx_alias=91+i, speaker_alias=175+i, module=f"{mid:08x}", instance=f"{iid:04x}",
                   subgraph=f"{sg:08x}", parameters=count, payload_bytes=size,
                   sizes={f"{p:08x}": len(v) for p, v in initial.items()})
        modes = acdb.tagged(parts, owner, sg, 0xc000000a, 0xaa000000)
        if variant == 13:
            require(set(modes) == {0, 1}, "endfire_modes")
            states = [modes[k][mid, iid, 0x1000f010] for k in (0, 1)]
            require(states[1] == initial[0x1000f010] and len(states[0]) == len(states[1]) == 40,
                    "endfire_initial")
            diff = [j for j, (x, y) in enumerate(zip(*[struct.unpack("<10I", v) for v in states])) if x != y]
            require(diff == [0, 1, 7], "endfire_switch")
            row.update(mode_keys=[0, 1], changed_word_offsets=diff, initial_matches_key=1)
        else:
            require(set(modes) == {0, 1, 2, 3}, "mode_keys")
            values = [struct.unpack("<I", modes[k][mid, iid, 0x080010bb])[0] for k in range(4)]
            expected = [0, 3, 1, 2] if variant != 16 else [0] + [0xffffffff]*3
            require(values == expected and acdb.u32(initial[0x08001026], 0) == 1, "effect_switch")
            row.update(mode_values=values)
        info[label] = row

    # Dynamic presets share some module IDs but have separate instances.
    overrides = {}
    for variant, low in custom.items():
        sg = 0xb0000000 + low
        require(graphs[variant, False] == [0xb000000c, sg, dma_sg] and
                (variant, True) not in graphs, "special_tx_chain")
        mid = 0x1000b501 if variant == 0x2000 else 0x1000ff50
        iid = one(i for i, (s, m, _) in owner.items() if (s, m) == (sg, mid))
        key = one(name for name, value in VOIP_CONFIG.items() if value == variant)
        overrides[key] = dict(subgraph=f"{sg:08x}", module=f"{mid:08x}", instance=f"{iid:04x}")
        if mid == 0x1000ff50:
            ctl = tables[sg][mid, iid, 0x1000f010]
            require(len(ctl) == 40 and ctl != tables[0xb00000e1][mid, 0x4b3c, 0x1000f010], "override")
    return dict(speaker_voip_variants=len(variants), variants=info, overrides=overrides,
                tx_chain_count=sum(not ref for _, ref in graphs), reference_chain_count=sum(ref for _, ref in graphs),
                tx_dma_masks=masks, initial_dma_channels=1, live_mask_verified=False)


def verify(key, data):
    require(hashlib.sha256(data).hexdigest() == FILES[key][1], "different_release_or_content")
    if key in BUILD_IDS:
        return binary(key, data)
    if key in ("effects", "system_effects"):
        return effects(data, key == "system_effects")
    if key == "props":
        props = set(data.splitlines())
        require({b"vendor.audio.feature.dynamic_ecns.enable=true", b"vendor.audio.hdr.record.enable=false",
                 b"ro.vendor.audio.sdk.fluencetype=none", b"persist.vendor.audio.fluence.voicecall=true",
                 b"persist.vendor.audio.fluence.voicerec=false"} <= props, "vendor_flags")
        return dict(dynamic_ecns=True, hdr_record=False)
    if key == "acdb":
        require(data[:4] == b"ACDB" and struct.unpack_from("<I", data, 8)[0] == len(data)-12, "acdb_header")
        variants = check_voip_graphs(data)
        names = set(re.findall(rb"/vendor/etc/acdbdata/nn_ns_models/[^/\0]+?\.pmd", data))
        require(len(names) == 3 and all(v.endswith(b"2.10_enpuv3.pmd") for v in names), "model_references")
        return dict(**variants, ns_model_references=len(names))
    if key.startswith("hdr_"):
        return check_hdr(key, data)
    return {"kv": voice_keys, "rm": resources, "policy": policy, "mixer": mixer}[key](data)


def self_test():
    def reject(fn, *args):
        try:
            fn(*args)
        except ValueError:
            return
        raise Mismatch("negative_test")

    fx = b"""<config><libraries><library name="q" path="libqcomvoiceprocessing.so"/></libraries>
      <effects><effect name="aec" library="q"/><effect name="ns" library="q"/></effects>
      <!-- <preprocess><stream type="mic"/></preprocess> -->
      <preprocess><stream type="voice_communication"><apply effect="aec"/><apply effect="ns"/>
      </stream></preprocess></config>"""
    effects(fx, False)
    effects(b"<config><!--<effects><effect name='agc'/></effects>--></config>", True)
    reject(effects, fx, True)
    reject(effects, fx.replace(b"voice_communication", b"mic"), False)
    reject(effects, fx.replace(b'apply effect="ns"', b'apply effect="agc"'), False)
    reject(effects, fx.replace(b"libqcom", b"libother"), False)
    reject(verify, "effects", fx)
    reject(voice_keys, b"<root/>")
    reject(policy, b"<root/>")
    reject(mixer, b"<root/>")
    reject(resources, b"<root/>")
    reject(check_hdr, "hdr_agc", b"1, # Enable\n-18, # targetLeveldB")
    reject(check_hdr, "hdr_limiter", b"nan, # Enable")
    reject(check_hdr, "hdr_hpf", b"1, # Enable\n0,1, # num")
    reject(check_hdr, "hdr_input", b"1, # Enable\n2, # ratio")
    reject(binary, "hal", bytes(64))
    reject(check_voip_graphs, bytes(12) + b"POOL" + b"\xff"*4)
    reject(dsp_name, bytes(128))


class Options(argparse.ArgumentParser):
    def error(self, message):
        self.print_usage(sys.stderr)
        self.exit(2, "Invalid arguments. See --help.\n")


def main():
    parser = Options(description=__doc__, allow_abbrev=False)
    parser.add_argument("--self-test", action="store_true", help="synthetic checks, default without files")
    parser.add_argument("--dsp", action="append", metavar="FILE", help="one stock ADSP module, repeatable")
    parser.add_argument("--hdr-folders", metavar="DIR", help="check all twelve camera/orientation folders")
    for key, (label, _) in FILES.items():
        parser.add_argument("--" + key.replace("_", "-"), metavar="FILE", help=label)
    args = vars(parser.parse_args())
    result = {}
    if args.pop("self_test") or all(path is None for path in args.values()):
        self_test()
        result["self_test"] = "passed"
    ok = True
    for key, path in args.items():
        if path is None:
            continue
        try:
            if key == "dsp":
                result[key] = [dsp_name(read_file(item)) for item in path]
            elif key == "hdr_folders":
                result[key] = hdr_folders(path)
            else:
                result[key] = verify(key, read_file(path))
        except Mismatch as error:
            ok = False
            result[key] = {"error": str(error)}
        except (OSError, ValueError, TypeError, KeyError, struct.error, ET.ParseError):
            ok = False
            result[key] = {"error": "unreadable"}
    print(json.dumps({"ok": ok, "checks": result}, sort_keys=True))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
