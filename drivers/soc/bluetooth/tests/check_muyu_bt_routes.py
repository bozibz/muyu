#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check selected, already extracted MUYU O81 stock route files. No device I/O.

Use --root with a directory containing odm/, vendor/ and vendor_dlkm/.
Individual options also work on their own. Never supply recordings.
"""
import argparse
import json
import os
from pathlib import Path
import re
import stat
import struct
import sys
from xml.etree import ElementTree as ET

TX = "PAL_DEVICE_IN_BLUETOOTH_SCO_HEADSET"
RX = "PAL_DEVICE_OUT_BLUETOOTH_SCO"
SPEAKER = "PAL_DEVICE_OUT_SPEAKER"
MIC = "PAL_DEVICE_IN_SPEAKER_MIC"
BACKENDS = ("SLIM-DEV1-RX-7", "SLIM-DEV1-TX-7")
DAIS = ("btfm_bt_sco_a2dp_slim_rx", "btfm_bt_sco_slim_tx")
PORTS = {"BT SCO": "OUT_BLUETOOTH_SCO", "BT SCO Headset": "OUT_BLUETOOTH_SCO_HEADSET",
         "BT SCO Car Kit": "OUT_BLUETOOTH_SCO_CARKIT", "BT SCO Headset Mic": "IN_BLUETOOTH_SCO_HEADSET"}
AUDIO = "odm/etc/audio/sku_cliffs/"
FILES = {
    "policy": "odm/etc/audio/sku_cliffs_qssi/audio_policy_configuration.xml",
    "resource": AUDIO + "resourcemanager_cliffs_mtp.xml",
    "mixer": AUDIO + "mixer_paths_cliffs_mtp.xml",
    "kv": "odm/etc/usecaseKvManager.xml",
    "card": "vendor/etc/card-defs.xml",
    "bt_policy": "vendor/etc/bluetooth_qti_audio_policy_configuration.xml",
    "vendor_props": "vendor/build.prop",
    "machine": "vendor_dlkm/lib/modules/machine_dlkm.ko",
    "slim": "vendor_dlkm/lib/modules/bt_fm_slim.ko",
}
EXTRA = {"dts": "saved live-fdt.dts", "live_props": "saved Android props_full_filtered.txt",
         "live_summary": "saved android-z64/audio/summary.txt (SCO status lines only)"}


class Mismatch(ValueError):
    pass


def check(ok, reason):
    if not ok:
        raise Mismatch(reason)


def read_file(path, status=False):
    st = os.lstat(path)
    check(stat.S_ISREG(st.st_mode) and 0 < st.st_size <= 8 << 20, "input_file")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as f:
        before = os.fstat(fd)
        check(os.path.samestat(before, st) and stat.S_ISREG(before.st_mode), "file_changed")
        if status:
            # Never report player, application, device or session information.
            selected = []
            while f.tell() < st.st_size:
                line = f.readline(st.st_size-f.tell())
                check(line, "file_changed")
                if line.lstrip().startswith((b"mScoManagedByAudio:", b"Bluetooth SCO on,", b"mScoAudioState:")):
                    selected.append(line)
            data = b"".join(selected)
        else:
            data = f.read(st.st_size + 1)
            check(len(data) == st.st_size, "file_changed")
        after = os.fstat(fd)
        check(after.st_mtime_ns == st.st_mtime_ns and after.st_size == st.st_size, "file_changed")
    return data


def xml(data):
    check(b"\0" not in data and b"<!DOCTYPE" not in data and b"<!ENTITY" not in data, "xml_declaration")
    return ET.fromstring(data)


def one(items, reason):
    matches = list(items)
    check(len(matches) == 1, reason)
    return matches[0]


def policy(data):
    module = one((m for m in xml(data).findall("modules/module") if m.get("name") == "primary"),
                 "primary_module")
    for tag, expected in PORTS.items():
        incoming = expected.startswith("IN_")
        dev = one((d for d in module.findall("devicePorts/devicePort") if d.get("tagName") == tag),
                  "sco_port")
        check(dev.get("type") == "AUDIO_DEVICE_" + expected and
              dev.get("role") == ("source" if incoming else "sink"), "sco_direction")
        p = one(dev.findall("profile"), "sco_profile")
        check(p.get("format") == "AUDIO_FORMAT_PCM_16_BIT" and
              p.get("channelMasks") == ("AUDIO_CHANNEL_IN_MONO" if incoming else "AUDIO_CHANNEL_OUT_MONO")
              and set(p.get("samplingRates", "").split()) == {"8000", "16000"}, "sco_media")
        sink, source = ("voip_tx", tag) if incoming else (tag, "voip_rx")
        check(any(r.get("type") == "mix" and r.get("sink") == sink and
                  source in [s.strip() for s in r.get("sources", "").split(",")]
                  for r in module.findall("routes/route")), "sco_route")
    for name, direction in (("voip_rx", "OUT"), ("voip_tx", "IN")):
        port = one((m for m in module.findall("mixPorts/mixPort") if m.get("name") == name), "voip_port")
        check(port.get("role") == ("source" if direction == "OUT" else "sink") and
              any(p.get("format") == "AUDIO_FORMAT_PCM_16_BIT" and
                  {"8000", "16000"} <= set(p.get("samplingRates", "").split()) and
                  "AUDIO_CHANNEL_" + direction + "_MONO" in p.get("channelMasks", "").split()
                  for p in port.findall("profile")), "voip_media")
    return {"outputs": 3, "inputs": 1, "mono_pcm16_hz": [8000, 16000]}


def bt_policy(data):
    root = xml(data)
    ports = {p.get("type", "") for p in root.findall("devicePorts/devicePort")}
    check(root.get("name") == "bluetooth_qti" and "AUDIO_DEVICE_OUT_BLUETOOTH_A2DP" in ports and
          not any("SCO" in t for t in ports), "qti_module")
    return {"sco_ports": 0}


def resource(data):
    root = xml(data)
    for key, be, name, rate, channels, bits in (
        (RX, BACKENDS[0], "bt-sco", 8000, 1, 16), (TX, BACKENDS[1], "bt-sco-mic", 8000, 1, 16),
        (SPEAKER, "TDM-LPAIF_VA-RX-PRIMARY", None, 48000, 4, 32),
        (MIC, "CODEC_DMA-LPAIF_RXTX-TX-3", None, 48000, 2, 16),
    ):
        kind = "out-device" if key.startswith("PAL_DEVICE_OUT") else "in-device"
        dev = one((d for d in root.findall("device_profile/" + kind) if d.findtext("id") == key), "pal_device")
        check(dev.findtext("back_end_name") == be and
              [dev.findtext(t) for t in ("samplerate", "channels", "bit_width")] ==
              [str(rate), str(channels), str(bits)], "pal_backend")
        if name:
            check(dev.findtext("snd_device_name") == name and dev.findtext("max_channels") == "1",
                  "pal_path")
            check(any(u.findtext("name") == "PAL_STREAM_VOICE_CALL" and u.findtext("priority") == "1"
                      for u in dev.findall("usecase")), "pal_voice")
        if key == TX:
            check(dev.findtext("ec_rx_device/id") == RX and
                  any(u.findtext("name") == "PAL_STREAM_VOIP_TX" for u in dev.findall("usecase")),
                  "pal_echo_pair")
        def use(name):
            return one((u for u in dev.findall("usecase") if u.findtext("name") == name), "pal_usecase")

        if key == SPEAKER:
            phone, app = use("PAL_STREAM_VOICE_CALL"), use("PAL_STREAM_VOIP_RX")
            check(phone.findtext("snd_device_name") == "speaker-mono-2" and
                  phone.findtext("channels") == "2" and app.findtext("snd_device_name") == "speaker",
                  "local_playback")
        if key == MIC:
            phone, app = use("PAL_STREAM_VOICE_CALL"), use("PAL_STREAM_VOIP_TX")
            check(app.findtext("snd_device_name") == "speaker-tmic-multi" and
                  app.findtext("channels") == "3" and app.findtext("ec_enable") == "1" and
                  phone.findtext("ec_enable") == "1" and phone.findtext("sidetone_mode") == "OFF",
                  "local_capture")
            for config, path, ch in (("dual-mic", "speaker-dmic-endfire", "2"), ("quad-mic", "quad-mic", "4")):
                row = one((c for c in phone.findall("custom-config") if c.get("key") == config), "mic_config")
                check(row.findtext("snd_device_name") == path and row.findtext("channels") == ch, "mic_route")
    return {"playback": BACKENDS[0], "capture": BACKENDS[1], "default_hz": 8000,
            "local_speaker_and_mic_overrides": True}


def mixer(data):
    root = xml(data)
    for prefix in ("bt-sco", "bt-sco-mic"):
        for suffix in ("", "-wb", "-swb"):
            path = one((p for p in root.findall("path") if p.get("name") == prefix + suffix), "mixer_path")
            check(not len(path) and not (path.text or "").strip(), "mixer_path_not_empty")
    return {"empty_sco_paths": 6}


def rules():
    for dev, key, value in ((RX, 0xa2, 3), (TX, 0xa3, 2)):
        for codec, mode in (("INVALID", 0), ("APTX_AD_SPEECH", 4), ("LC3", 5)):
            pairs = {key: value, 0xb4: 1}
            if mode:
                pairs[0xb5] = mode
            yield "device", dev, {"CodecFormat": "CODEC_TYPE_" + codec}, pairs
    for direction, sid, did, device, pp, voip, call in (
        ("RX", 0xa1, 0xa2, RX, 0xac, 5, 16), ("TX", 0xb1, 0xa3, TX, 0xad, 4, 7)
    ):
        dev = 3 if device == RX else 2
        stream = "PAL_STREAM_VOIP_" + direction
        yield "stream", stream, {}, {sid: voip}
        yield "stream", "PAL_STREAM_VOICE_CALL", {"Direction": direction}, {sid: call, 0xb3: 1}
        yield "devicepp", device, {"StreamType": stream}, {did: dev, pp: 3 if device == RX else 7}
        yield "devicepp", device, {"StreamType": "PAL_STREAM_VOICE_CALL"}, {did: dev, pp: 5 if device == RX else 8}
        yield "stream", "PAL_STREAM_LOOPBACK", {
            "Direction": direction, "SubType": "PAL_STREAM_LOOPBACK_HFP_RX"
        }, {sid: 12 if direction == "RX" else 5}
    yield "devicepp", SPEAKER, {"StreamType": "PAL_STREAM_LOOPBACK", "SubType": "PAL_STREAM_LOOPBACK_HFP_RX"}, {
        0xa2: 1, 0xac: 4}
    yield "devicepp", MIC, {"StreamType": "PAL_STREAM_LOOPBACK", "SubType": "PAL_STREAM_LOOPBACK_HFP_TX"}, {
        0xa3: 1, 0xad: 6}


def kv(data):
    root = xml(data)
    total = 0
    for kind, target, attrs, pairs in rules():
        key = "type" if kind == "stream" else "id"
        rows = (r for d in root.findall(f"{kind}s/{kind}") if d.get(key) == target
                for r in d.findall("keys_and_values") if all(r.get(k) == v for k, v in attrs.items()))
        row = one(rows, "graph_selector")
        actual = [(int(g.get("key", ""), 0), int(g.get("value", ""), 0)) for g in row.findall("graph_kv")]
        expected = [(k << 24, (k << 24) | v) for k, v in pairs.items()]
        check(sorted(actual) == sorted(expected), "graph_kv")
        total += 1
    return {"selectors": total}


def card(data):
    selected = one((c for c in xml(data).findall("card") if c.findtext("name") == "pineapplevirtualsndcard"
                    and c.findtext("id") == "100"), "agm_card")
    for number, name in enumerate(("VOICEMMODE1p", "VOICEMMODE2p", "VOICEMMODE1c", "VOICEMMODE2c"), 106):
        pcm = one((d for d in selected.findall("pcm-device") if d.findtext("name") == name), "voice_fe")
        playback = number < 108
        check(pcm.findtext("id") == str(number) and
              pcm.findtext("pcm_plugin/so-name") == "libagm_pcm_plugin.so" and
              [pcm.findtext("props/" + k) for k in ("playback", "capture", "session_mode")] ==
              [str(int(playback)), str(int(not playback)), "1"], "voice_fe_direction")
    return {"voice_playback_candidates": [106, 107], "voice_capture_candidates": [108, 109]}


def dts(data):
    text = data.decode()
    for node, props in (
        ("btfmslim-driver", {"qcom,btslimrx-channels": [157, 158], "qcom,btslimtx-channels": [159, 160]}),
        ("pineapple_snd: sound", {"qcom,wcn-bt": [1]}),
    ):
        body = one(re.findall(re.escape(node) + r"\s*\{([^{}]*)\}\s*;", text), "dts_node")
        for prop, values in props.items():
            item = one(re.findall(re.escape(prop) + r"\s*=\s*<([^<>;]+)>;", body), "dts_property")
            check([int(v, 0) for v in item.split()] == values, "dts_channels")
    check('qcom,model = "cliffs-mtp-snd-card"' in body, "dts_model")
    return {"rx_channels": [157, 158], "tx_channels": [159, 160]}


def properties(data, live=False):
    lines = data.decode().splitlines()
    keys = ["vendor.audio.feature.hfp.enable", "ro.vendor.audio.policy.engine.odm",
            "ro.vendor.audio.btsamplerate.adaptive"]
    for key in keys:
        values = [s.split("=", 1)[1] for s in lines if s.startswith(key + "=")]
        if live:
            values = [s.split(": ", 1)[1].strip("[]") for s in lines if s.startswith("[" + key + "]: ")]
        check(values == ["true"], "audio_property")
    return {"enabled_flags": len(keys)}


def live_summary(data):
    text = data.decode()
    match = one(re.findall(r"(?m)^\s*Bluetooth SCO on, requested: (true|false), applied: (true|false)\s*$", text),
                "sco_status")
    state = one(re.findall(r"(?m)^\s*mScoAudioState: (SCO_STATE_[A-Z_]+)\s*$", text), "sco_state")
    return {"requested": match[0] == "true", "applied": match[1] == "true", "inactive": state == "SCO_STATE_INACTIVE"}


class Module:
    """Follow AArch64 data relocations without loading code."""
    def __init__(self, data, expected):
        check(len(data) >= 64, "elf_header")
        h = struct.unpack_from("<16sHHIQQQIHHHHHH", data)
        check(h[0][:7] == b"\x7fELF\x02\x01\x01" and h[1:4] == (1, 183, 1) and h[11] == 64 and
              0 < h[12] <= 512 and h[6] + h[12]*64 <= len(data), "elf_table")
        sections = [struct.unpack_from("<IIQQQQIIQQ", data, h[6]+64*i) for i in range(h[12])]

        def section(n, kind=1):
            check(0 < n < len(sections), "elf_index")
            typ, _, _, off, size = sections[n][1:6]
            check(typ == kind and off+size <= len(data), "elf_region")
            return memoryview(data)[off:off+size]

        tab = one((i for i, s in enumerate(sections) if s[1] == 2), "elf_symtab")
        names = bytes(section(sections[tab][6], 3))
        table = section(tab, 2)
        check(len(table) <= 65536*24 and len(table) % 24 == 0, "elf_symbols")
        syms = list(struct.iter_unpack("<IBBHQQ", table))
        self.objects, self.rels = {}, {}
        for key, info, _, sec, off, size in syms:
            stop = names.find(b"\0", key, key+80)
            name = names[key:stop] if stop >= 0 else b""
            if name in expected:
                check((info & 15) == 1 and name not in self.objects and size == expected[name] and
                      off+size <= len(section(sec)), "elf_object")
                self.objects[name] = (sec, off)
        check(self.objects.keys() == expected.keys(), "dai_symbols")
        for i, entry in enumerate(sections):
            if entry[1] != 4 or entry[6] != tab:
                continue
            body = section(i, 4)
            check(len(body) % 24 == 0, "elf_relocation")
            for off, info, addend in struct.iter_unpack("<QQq", body):
                if info & 0xffffffff != 257:  # R_AARCH64_ABS64
                    continue
                key = (entry[7], off)
                check(info >> 32 < len(syms) and key not in self.rels, "relocation_target")
                _, _, _, sec, base, _ = syms[info >> 32]
                self.rels[key] = (sec, base+addend)
        self.region = section

    def target(self, obj, offset):
        sec, base = self.objects[obj]
        target = self.rels.get((sec, base+offset))
        check(target is not None, "missing_relocation")
        return target

    def text(self, obj, offset, expected):
        sec, start = self.target(obj, offset)
        value = expected.encode() + b"\0"
        check(start >= 0 and self.region(sec)[start:start+len(value)] == value, "dai_name")


def machine(data):
    link = b"msm_wcn_be_dai_links"
    names = [b"slimbus_7_rx_codecs", b"slimbus_7_tx_codecs"]
    m = Module(data, {link: 0x1a0, names[0]: 24, names[1]: 24})
    for i, codec in enumerate(names):
        m.text(link, i*0xd0, BACKENDS[i])
        check(m.target(link, i*0xd0+0x20) == m.objects[codec], "dai_link")
        m.text(codec, 0, "btfmslim_slave")
        m.text(codec, 16, DAIS[i])
    return {"linked_sco_backends": 2}


def slim(data):
    name = b"btfmslim_dai"
    m = Module(data, {name: 0x380})
    sec, base = m.objects[name]
    for i, (dai, stream, label) in enumerate(((0x1c0, 0x268, "SCO A2DP RX Playback"),
                                              (0xe0, 0x160, "SCO TX Capture"))):
        m.text(name, dai, DAIS[i])
        m.text(name, stream, label)
        # Capability masks and limits of the DAI, not a negotiated rate.
        values = struct.unpack_from("<QIIIII", m.region(sec), base+stream+8)
        check(values == (4, 0x16ca, 8000, 192000, 1, 1), "dai_media")
    return {"mono_dais": 2, "s16_le": True}


def self_test():
    def reject(fn, data):
        try:
            fn(data)
        except Mismatch:
            return
        raise Mismatch("negative_case")

    graph = ET.Element("graph_key_value_pair_info")
    for kind, target, selectors, pairs in rules():
        group = graph.find(kind + "s")
        if group is None:
            group = ET.SubElement(graph, kind + "s")
        entry = ET.SubElement(group, kind, {"type" if kind == "stream" else "id": target})
        row = ET.SubElement(entry, "keys_and_values", selectors)
        for k, v in pairs.items():
            ET.SubElement(row, "graph_kv", key=hex(k << 24), value=hex((k << 24) | v))
    data = ET.tostring(graph)
    kv(data)
    for old, wrong in ((b"0xb4000001", b"0xb4000002"), (b"0xa2000003", b"0xa3000002"),
                       (b"0xad000007", b"0xad000008"), (b"HFP_TX", b"HFP_RX")):
        reject(kv, data.replace(old, wrong, 1))

    ports = ET.Element("audioPolicyConfiguration")
    module = ET.SubElement(ET.SubElement(ports, "modules"), "module", name="primary")
    mix, dev, routes = (ET.SubElement(module, k) for k in ("mixPorts", "devicePorts", "routes"))
    for tag, kind in PORTS.items():
        incoming = kind.startswith("IN_")
        p = ET.SubElement(dev, "devicePort", tagName=tag, type="AUDIO_DEVICE_"+kind,
                          role="source" if incoming else "sink")
        profile = {"format": "AUDIO_FORMAT_PCM_16_BIT", "samplingRates": "8000 16000",
                   "channelMasks": "AUDIO_CHANNEL_IN_MONO" if incoming else "AUDIO_CHANNEL_OUT_MONO"}
        ET.SubElement(p, "profile", profile)
        ET.SubElement(routes, "route", type="mix", sink="voip_tx" if incoming else tag,
                      sources=tag if incoming else "voip_rx")
        if tag in ("BT SCO", "BT SCO Headset Mic"):
            f = ET.SubElement(mix, "mixPort", name="voip_tx" if incoming else "voip_rx",
                              role="sink" if incoming else "source")
            ET.SubElement(f, "profile", profile)
    data = ET.tostring(ports)
    policy(data)
    reject(policy, data.replace(b"8000 16000", b"44100"))
    reject(policy, data.replace(b"voip_tx", b"voip_rx", 1))
    reject(policy, data.replace(b"IN_MONO", b"IN_STEREO", 1))
    config = (b'btfmslim-driver { qcom,btslimrx-channels = <157 158>; qcom,btslimtx-channels = <159 160>; };'
              b'pineapple_snd: sound { qcom,wcn-bt = <1>; qcom,model = "cliffs-mtp-snd-card"; };')
    dts(config)
    reject(dts, config.replace(b"160", b"161"))
    paths = b'<mixer>' + b''.join(f'<path name="bt-sco{mic}{mode}"/>'.encode()
                                  for mic in ("", "-mic") for mode in ("", "-wb", "-swb")) + b'</mixer>'
    mixer(paths)
    reject(mixer, paths.replace(b"/>", b"><ctl/></path>", 1))
    hardware = ET.Element("device_profile")
    for direction, key, be, path, rate, ch, width in (
        ("in", TX, "SLIM-DEV1-TX-7", "bt-sco-mic", 8000, 1, 16),
        ("out", RX, "SLIM-DEV1-RX-7", "bt-sco", 8000, 1, 16),
        ("in", MIC, "CODEC_DMA-LPAIF_RXTX-TX-3", "local-mic", 48000, 2, 16),
        ("out", SPEAKER, "TDM-LPAIF_VA-RX-PRIMARY", "local-speaker", 48000, 4, 32),
    ):
        d = ET.SubElement(hardware, direction+"-device")
        for field, value in (("id", key), ("back_end_name", be), ("snd_device_name", path),
                             ("samplerate", rate), ("max_channels", ch), ("channels", ch), ("bit_width", width)):
            ET.SubElement(d, field).text = str(value)
        case = ET.SubElement(d, "usecase")
        ET.SubElement(case, "name").text = "PAL_STREAM_VOICE_CALL"
        ET.SubElement(case, "priority").text = "1"
        if key == TX:
            ET.SubElement(ET.SubElement(d, "ec_rx_device"), "id").text = RX
            ET.SubElement(ET.SubElement(d, "usecase"), "name").text = "PAL_STREAM_VOIP_TX"
        elif key == SPEAKER:
            ET.SubElement(case, "channels").text = "2"
            ET.SubElement(case, "snd_device_name").text = "speaker-mono-2"
            app = ET.SubElement(d, "usecase")
            ET.SubElement(app, "name").text = "PAL_STREAM_VOIP_RX"
            ET.SubElement(app, "snd_device_name").text = "speaker"
        elif key == MIC:
            ET.SubElement(case, "ec_enable").text = "1"
            ET.SubElement(case, "sidetone_mode").text = "OFF"
            for config, path, ch in (("dual-mic", "speaker-dmic-endfire", "2"), ("quad-mic", "quad-mic", "4")):
                row = ET.SubElement(case, "custom-config", key=config)
                ET.SubElement(row, "snd_device_name").text = path
                ET.SubElement(row, "channels").text = ch
            app = ET.SubElement(d, "usecase")
            ET.SubElement(app, "name").text = "PAL_STREAM_VOIP_TX"
            ET.SubElement(app, "snd_device_name").text = "speaker-tmic-multi"
            ET.SubElement(app, "channels").text = "3"
            ET.SubElement(app, "ec_enable").text = "1"
    data = b"<root>" + ET.tostring(hardware) + b"</root>"
    resource(data)
    reject(resource, data.replace(b"TX-7", b"TX-8"))
    reject(resource, data.replace(b"speaker-mono-2", b"speaker"))
    reject(resource, data.replace(b"speaker-tmic-multi", b"bt-sco-mic"))
    reject(resource, data.replace(b"8000<", b"44100<", 1))
    reject(resource, data.replace(b"ec_rx_device", b"ec_tx_device"))
    bt = (b'<module name="bluetooth_qti"><devicePorts>'
          b'<devicePort type="AUDIO_DEVICE_OUT_BLUETOOTH_A2DP"/></devicePorts></module>')
    bt_policy(bt)
    reject(bt_policy, bt.replace(b"A2DP", b"SCO"))
    check(live_summary(b"Bluetooth SCO on, requested: false, applied: false\nmScoAudioState: SCO_STATE_INACTIVE") ==
          {"requested": False, "applied": False, "inactive": True}, "status_parser")
    reject(machine, bytes(64))
    reject(slim, b"SLIM-DEV1-RX-7")
    return "passed"


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Mismatch("arguments")


def main():
    parser = Parser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--root", type=Path, help="root of an extracted partition tree")
    parser.add_argument("--self-test", action="store_true")
    for key, description in {**FILES, **EXTRA}.items():
        parser.add_argument("--" + key.replace("_", "-"), type=Path, help=description)
    args = parser.parse_args()
    checks = {"policy": policy, "resource": resource, "mixer": mixer, "kv": kv,
              "card": card, "bt_policy": bt_policy, "vendor_props": properties,
              "machine": machine, "slim": slim, "dts": dts, "live_summary": live_summary,
              "live_props": lambda data: properties(data, True)}
    report = {}
    if args.self_test:
        report["synthetic"] = self_test()
    for key, fn in checks.items():
        path = getattr(args, key)
        if args.root and key in FILES:
            check(not path, "ambiguous_path")
            path = args.root / FILES[key]
        if path:
            report[key] = fn(read_file(path, key == "live_summary"))
    check(report, "explicit_input_required")
    report["call_verified"] = False
    print(json.dumps(report, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except Mismatch as error:
        sys.exit("Route check failed, " + str(error))
    except (ValueError, OSError, ET.ParseError, LookupError, struct.error):
        sys.exit("Route check failed, invalid or unreadable input")
