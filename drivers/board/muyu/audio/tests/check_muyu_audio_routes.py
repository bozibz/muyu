#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check O81 local speaker and microphone routes using saved configuration and counters only.

--root expects extracted odm/, vendor/ and vendor_dlkm/ directories.
Use individual options to inspect one source. No image mounting, audio or device operations.
"""
import argparse
import json
import os
from pathlib import Path
import re
import runpy
import stat
import struct
import sys
from xml.etree import ElementTree as ET

ROOT = Path(__file__).resolve().parents[5]
AUDIO = "odm/etc/audio/sku_cliffs/"
MODULE = "vendor_dlkm/lib/modules/"
FILES = {
    "policy": "odm/etc/audio/sku_cliffs_qssi/audio_policy_configuration.xml",
    "resource": AUDIO + "resourcemanager_cliffs_mtp.xml",
    "mixer": AUDIO + "mixer_paths_cliffs_mtp.xml",
    "overlay": AUDIO + "mixer_paths_overlay_static.xml",
    "dynamic": AUDIO + "mixer_paths_overlay_dynamic.xml",
    "kv": "odm/etc/usecaseKvManager.xml",
    "card": "vendor/etc/card-defs.xml",
    "machine": MODULE + "machine_dlkm.ko",
    "tx_macro": MODULE + "lpass_cdc_tx_macro_dlkm.ko",
    "va_macro": MODULE + "lpass_cdc_va_macro_dlkm.ko",
    "wcd": MODULE + "wcd939x_dlkm.ko",
    "amp": MODULE + "aw882xx_dlkm.ko",
    "acf": "odm/firmware/aw882xx_acf.bin",
}
EXTRA = {"dts": "saved O81 live-fdt.dts", "board": "boards/muyu/board.toml",
         "amp_state": "saved aw882xx_live.txt", "mic_log": "saved mic-test DONE counters",
         "model_report": "JSON from mic_route_host --json"}
SPEAKER = "PAL_DEVICE_OUT_SPEAKER"
HANDSET = "PAL_DEVICE_IN_HANDSET_MIC"
MIC = "PAL_DEVICE_IN_SPEAKER_MIC"
ECHO = "PAL_DEVICE_IN_ECHO_REF"
EXT = "PAL_DEVICE_IN_EXT_EC_REF"
TDM, DMA = "TDM-LPAIF_VA-RX-PRIMARY", "CODEC_DMA-LPAIF_RXTX-TX-3"
# (AMIC, ADC, DEC, SWR_MIC) in XML declaration order, not physical L/R.
ROUTES = {
    "handset-dmic-endfire": [(1, 1, 2, 4), (5, 3, 5, 8)],
    "speaker-tmic-multi": [(5, 4, 2, 9), (1, 1, 3, 4), (3, 2, 4, 5)],
    "va-mic-dmic": [(1, 1, 0, 4), (5, 4, 1, 9)],
    "handset-stereo-dmic-ef": [(5, 1, 0, 4), (5, 2, 1, 5), (1, 3, 5, 8), (1, 4, 3, 9)],
}
SINGLE = {"main-mic": [(3, 3, 5, 8)], "sidetop-mic": [(5, 2, 2, 5)],
          "sidebottom-mic": [(1, 1, 1, 4)], "back-mic": [(4, 4, 3, 9)]}
PROJECT = [(1, 1, 0, 0), (5, 4, 1, 3)]
BIAS = [0, 1, 2, 3, 3, 4]


class Mismatch(ValueError):
    pass


def check(ok, reason):
    if not ok:
        raise Mismatch(reason)


def one(items, reason):
    entries = list(items)
    check(len(entries) == 1, reason)
    return entries[0]


def read(path, counters=False):
    before = os.lstat(path)
    check(stat.S_ISREG(before.st_mode) and 0 < before.st_size <= 8 << 20, "input_file")
    fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd, "rb") as f:
        info = os.fstat(fd)
        check(stat.S_ISREG(info.st_mode) and os.path.samestat(before, info), "input_changed")
        if counters:
            rows = []
            while f.tell() < before.st_size:
                line = f.readline(before.st_size - f.tell())
                check(line, "input_changed")
                if b"muyu mic-test: DONE " in line:
                    rows.append(line.partition(b"muyu mic-test: DONE ")[2])
            data = b"".join(rows)
        else:
            data = f.read(before.st_size + 1)
            check(len(data) == before.st_size, "input_changed")
        final = os.fstat(fd)
        check(final.st_size == before.st_size and final.st_mtime_ns == before.st_mtime_ns, "input_changed")
        return data


def xml(data):
    check(not any(s in data for s in (b"<!DOCTYPE", b"<!ENTITY", b"\0")), "xml_type")
    return ET.fromstring(data)


def lane_table(rows):
    # DIN numbering starts at 2 for SWR_MIC0..3. Zero disables the SMIC MUX.
    return [[mic, adc, BIAS[mic], dec, 2 + smic//4, 1 << (smic % 4), smic + 1]
            for mic, adc, dec, smic in rows]


def controls(root, name):
    p = one((p for p in root.findall("path") if p.get("name") == name), "path")
    pairs = [(c.attrib["name"], c.attrib["value"]) for c in p.findall("ctl")]
    check(len(dict(pairs)) == len(pairs), "duplicate_ctl")
    return dict(pairs)


def parse_lanes(root, name):
    controls_ = controls(root, name)
    macro = "VA" if name == "va-mic-dmic" else "TX"
    decs = {}
    for key, value in controls_.items():
        match = re.fullmatch(macro + r" SMIC MUX([0-7])", key)
        if match:
            dec = int(match[1])
            check(value not in decs and controls_.get(f"{macro} DEC{dec} MUX") == "SWR_MIC" and
                  controls_.get(f"{macro}_AIF1_CAP Mixer DEC{dec}") == "1", "dec_mux")
            decs[value] = dec
    lanes = []
    for key, value in controls_.items():
        match = re.fullmatch(r"ADC([1-4]) MUX", key)
        if not match:
            continue
        adc = int(match[1])
        mic = re.fullmatch(f"CH{adc}_AMIC([1-5])", value)
        bus = re.fullmatch(r"SWRM_TX([1-3])_CH([1-4])", controls_.get(f"ADC{adc} ChMap", ""))
        check(mic and bus and controls_.get(f"ADC{adc}_MIXER Switch") == "1", "adc_mux")
        pin = int(mic[1])
        check(controls_.get(f"AMIC{pin}_MIXER Switch") == "1", "amic_switch")
        tx, ch = int(bus[1]), int(bus[2])
        smic = 4*(tx-1) + ch-1
        dec = decs.pop(f"SWR_MIC{smic}", None)
        check(dec is not None, "swire_crossbar")
        lanes.append([pin, adc, BIAS[pin], dec, tx+1, 1 << (ch-1), smic+1])
    check(lanes and not decs, "missing_lane")
    return lanes


def overlay(data):
    root = xml(data)
    paths = {**ROUTES, **SINGLE}
    paths["speaker-tmic-single"] = ROUTES["speaker-tmic-multi"] + [(4, 3, 5, 8)]
    layouts = {name: parse_lanes(root, name) for name in paths}
    check(all(layouts[k] == lane_table(rows) for k, rows in paths.items()), "stock_lanes")
    amps = {"speaker": [0, 1, 2, 3], "speaker-mono-2": [0, 1],
            "speaker-tl": [0], "speaker-tr": [1], "speaker-bl": [3], "speaker-br": [2]}
    for name, channels in amps.items():
        c = controls(root, name)
        mode = "Voice" if name == "speaker-mono-2" else "Music"
        check({k for k in c if k.endswith("_switch")} == {f"aw_dev_{i}_switch" for i in channels}
              and all(c[f"aw_dev_{i}_switch"] == "Enable" and c.get(f"aw_dev_{i}_prof") == mode
                      for i in channels), "amplifier_selection")
    return layouts


def policy(data):
    root = xml(data)
    mod = one((m for m in root.findall("modules/module") if m.get("name") == "primary"), "primary_module")
    def profile(port, role, mask, packed=False):
        name, tag = ("devicePorts/devicePort", "tagName") if port[0].isupper() else ("mixPorts/mixPort", "name")
        p = one((p for p in mod.findall(name) if p.get(tag) == port), "policy_port")
        fmt = "AUDIO_FORMAT_PCM_" + ("24_BIT_PACKED" if packed else "16_BIT")
        check(p.get("role") == role and any(q.get("format") == fmt and
              "48000" in q.get("samplingRates", "").split() and "AUDIO_CHANNEL_" + mask in
              q.get("channelMasks", "").split() for q in p.findall("profile")), "policy_media")
    for key in ("primary output", "deep_buffer"):
        profile(key, "source", "OUT_STEREO", True)
    profile("Speaker", "sink", "OUT_STEREO")
    for name in ("Built-In Mic", "Built-In Back Mic"):
        profile(name, "source", "IN_STEREO")
    profile("primary input", "sink", "IN_STEREO")
    profile("quad mic", "sink", "INDEX_MASK_4")
    profile("Echo Reference", "source", "IN_MONO")
    for sink, sources in (("Speaker", {"primary output", "voip_rx", "deep_buffer"}),
                          ("primary input", {"Built-In Mic", "Built-In Back Mic", "Echo Reference"})):
        check(any(r.get("sink") == sink and sources <= set(r.get("sources", "").split(","))
                  for r in mod.findall("routes/route")), "policy_mix")
    return {"primary_mix_bits": 24, "speaker_port_bits": 16, "echo_channels": 1}


def resource(data):
    root = xml(data)
    def device(name):
        return one((d for d in root.findall("device_profile/*") if d.findtext("id") == name), "pal_id")

    def attributes(d, **expected):
        check(all(d.findtext(k) == str(v) for k, v in expected.items()), "pal_settings")

    def stream(device_id, name):
        return one((u for u in device(device_id).findall("usecase") if u.findtext("name") == "PAL_STREAM_" + name),
                   "pal_stream")

    attributes(device(SPEAKER), back_end_name=TDM, channels=4, samplerate=48000, bit_width=32,
               snd_device_name="speaker", speaker_protection_enabled=1, ext_ec_ref_enabled=0)
    attributes(stream(SPEAKER, "VOICE_CALL"), channels=2, snd_device_name="speaker-mono-2")
    attributes(stream(SPEAKER, "VOIP_RX"), snd_device_name="speaker")
    for name in (HANDSET, MIC):
        attributes(device(name), back_end_name=DMA, channels=2, max_channels=4, samplerate=48000,
                   bit_width=16, snd_device_name="handset-dmic-endfire", ec_enable=0)
        check(SPEAKER in [e.text for e in device(name).findall("ec_rx_device/id")], "ec_source")
    for key, name, channels in ((HANDSET, "dual-adc", 2), (MIC, "record-customized", 4)):
        case = stream(key, "DEEP_BUFFER").find("custom-config[@key='"+name+"']")
        check(case is not None, "dual_adc")
        attributes(case, channels=channels, bit_width=24, snd_device_name="handset-stereo-dmic-ef")
    attributes(stream(MIC, "VOIP_TX"), channels=3, ec_enable=1, snd_device_name="speaker-tmic-multi")
    attributes(stream(MIC, "VOICE_CALL"), ec_enable=1, sidetone_mode="OFF")
    attributes(device(ECHO), back_end_name="PCM_DUMMY-TX-0", snd_device_name="echo-ref-record",
               channels=1, bit_width=16, samplerate=48000)
    attributes(device(EXT), back_end_name="TDM-LPAIF_VA-TX-PRIMARY", channels=4, bit_width=32, samplerate=96000)
    attributes(device("PAL_DEVICE_IN_HANDSET_VA_MIC"), back_end_name="CODEC_DMA-LPAIF_VA-TX-0",
               channels=1, max_channels=2, samplerate=48000, bit_width=16)
    pairs = {s.findtext("name"): {d.text for d in s.findall("policies/ec_ref/disabled_stream")}
             for s in root.findall("in_streams/in_stream")}
    check(all("PAL_STREAM_GENERIC" in pairs.get(s, set()) for s in ("PAL_STREAM_VOIP_TX", "PAL_STREAM_DEEP_BUFFER")),
          "ec_policy")
    return {"speaker_channels": 4, "speaker_bits": 32, "default_mics": 2,
            "voip_mics": 3, "external_echo": False}


def mixer(data):
    root = xml(data)
    check(root.find("path[@name='quad-mic']/path[@name='speaker-qmic']") is not None, "quad_mic")
    check(controls(root, "ext_ec_ref_tx") == {"WSA RX_MIX EC0_MUX": "RX_MIX_TX0",
          "WSA RX_MIX EC1_MUX": "RX_MIX_TX1"}, "ec_test_controls")
    for angle in ("landscape", "portrait", "inverted-landscape", "inverted-portrait"):
        check(root.find("path[@name='unprocessed-hdr-mic-" + angle + "']") is not None, "hdr_orientation")
    return {"hdr_orientation_paths": 4}


def dynamic(data):
    root = xml(data)
    check([p.get("name") for p in root.findall("path")] == ["headphones"], "dynamic_overlay")
    return {"speaker_or_mic_overrides": 0}


def graph(data):
    root = xml(data)
    checks = 0

    def expect(kind, name, pairs, **attrs):
        nonlocal checks
        key = "type" if kind == "stream" else "id"
        row = one((row for d in root.findall(kind+"s/"+kind) if d.get(key) == name
                   for row in d.findall("keys_and_values") if row.attrib == attrs), "agm_selection")
        actual = [(int(p.attrib["key"], 0), int(p.attrib["value"], 0)) for p in row.findall("graph_kv")]
        check(sorted(actual) == sorted(pairs), "agm_graph")
        checks += 1

    for name, key, value in ((SPEAKER, 0xa2, 1), (MIC, 0xa3, 1), (HANDSET, 0xa3, 4),
                             (ECHO, 0xa3, 13), (EXT, 0xd7, 1)):
        expect("device", name, [(key << 24, (key << 24) + value)])
    for direction, key in (("RX", 0xa1000000), ("TX", 0xb1000000)):
        expect("stream", "PAL_STREAM_DEEP_BUFFER", [(key, key+1), (0xab000000, 1)],
               Direction=direction, Instance="1")
    for name, stream, pp in ((SPEAKER, "VOIP_RX", 3), (SPEAKER, "VOICE_CALL", 5),
                             (MIC, "VOIP_TX", 13), (MIC, "VOICE_CALL", 8)):
        dev, proc = (0xa2000000, 0xac000000) if name == SPEAKER else (0xa3000000, 0xad000000)
        expect("devicepp", name, [(dev, dev+1), (proc, proc+pp)], StreamType="PAL_STREAM_"+stream)
    return {"verified_selectors": checks}


def card(data):
    c = one((c for c in xml(data).findall("card") if c.findtext("name") == "pineapplevirtualsndcard"), "agm_card")
    check(c.findtext("id") == "100", "card_id")
    for i, direction in ((100, "playback"), (101, "capture")):
        p = one((d for d in c.findall("pcm-device") if d.findtext("id") == str(i)), "pcm_device")
        check(p.findtext("name") == f"PCM{i}" and p.findtext("props/"+direction) == "1" and
              p.findtext("pcm_plugin/so-name") == "libagm_pcm_plugin.so", "pcm_direction")
    return {"pcm_candidates": 2}


def dts(data):
    text = data.decode()

    def numbers(body, name):
        match = one(re.findall(re.escape(name)+r"\s*=\s*<([^;<>]*)>;", body), "fdt_property")
        return [int(x, 0) for x in match.split()]

    check('qcom,model = "cliffs-mtp-snd-card"' in text and 'i2c4 = "/soc/qcom,qupv3_1_geni_se@8c0000/i2c@88c000"'
          in text, "fdt_card")
    check(numbers(text, "qcom,tdm-max-slots") == [4], "tdm_slots")
    for ch, (reset, irq) in enumerate(zip((30,149,123,124), (47,69,31,129))):
        node = one(re.findall(rf"aw882xx_smartpa@{52+ch:x}\s*\{{([^{{}}]+)\}};", text), "amp_node")
        check(numbers(node, "reg") == [52+ch] and numbers(node, "sound-channel") == [ch] and
              numbers(node, "irq-gpio")[1:2] == [irq] and numbers(node, "reset-gpio")[1:2] == [reset] and
              'compatible = "awinic,aw882xx_smartpa"' in node and 'status = "ok"' in node, "amp_wiring")
    codec = one(re.findall(r"wcd939x-codec\s*\{([^{}]+)\};", text), "wcd_node")
    for i in range(1, 5):
        check(numbers(codec, f"qcom,cdc-micbias{i}-mv") == [2750], "micbias")
    for i in range(1, 6):
        check(f'"AMIC{i}", "MIC BIAS{BIAS[i]}"' in text, "bias_map")
    chmap = numbers(codec, "qcom,tx_swr_ch_map")
    check(chmap[:20] == [0,30,1,0,46, 0,31,2,0,47, 1,32,1,0,48, 1,33,2,0,49], "wcd_tx_map")
    master = one(re.findall(r"va_swr_master\s*\{([^{}]+)wcd937x-tx-slave", text), "swr_master")
    values = numbers(master, "qcom,swr-port-mapping")
    check(len(values) % 3 == 0, "swr_mapping")
    triples = list(zip(values[::3], values[1::3], values[2::3]))
    for i in range(12):
        check(triples.count((2+i//4, 46+i, 1 << (i%4))) == 1, "swr_mapping")
    return {"amp_channels": 4, "micbias_mv": 2750, "swr_mic_channels": 12}


def board(data):
    import tomllib
    audio = tomllib.loads(data.decode())["audio"]
    cap = audio["capture"]
    check(audio["amp_addresses"] == [52,53,54,55] and audio["amp_reset_gpios"] == [30,149,123,124]
          and audio["amp_irq_gpios"] == [47,69,31,129] and audio["amp_chip_id"] == 0x2113, "board_amp")
    check([audio[k] for k in ("sample_rate", "tdm_slots", "slot_width", "data_delay")] == [48000,4,32,1] and
          audio["landscape_slot_positions"] == ["bottom-left","top-right","top-left","bottom-right"], "board_slots")
    check(cap["channels"] == 2 and cap["tx_port_mapping"][0] == 2 and cap["tx_sample_interval"][1] == 1 and
          cap["tx_lane"][1] == 1 and cap["micbias_mv"] == 2750, "board_swr")
    lanes = [[mic,adc,bias,dec,cap["tx_port_mapping"][0],1 << (adc-1),adc]
             for mic,adc,bias,dec in cap["paths"] if 1 <= adc <= 4]
    check(lanes == lane_table(PROJECT), "board_routes")
    return lanes


def module(data, targets):
    # Reuse just the existing read-only ELF64 data/relocation reader from this checkout.
    reader = runpy.run_path(str(ROOT / "drivers/soc/bluetooth/tests/check_muyu_bt_routes.py"))
    return reader["Module"](data, targets)


def machine(data):
    play, capture = b"msm_tdm_dai_links", b"msm_rx_tx_cdc_dma_be_dai_links"
    amps, codec = b"quin_tdm_rx_0_codecs", b"tx_dma_tx3_codecs"
    m = module(data, {play: 3328, capture: 1664, amps: 96, codec: 96})
    for link, i, name, obj in ((play, 8, TDM, amps), (capture, 6, DMA, codec)):
        m.text(link, i*208, name)
        check(m.target(link, i*208+32) == m.objects[obj], "asoc_codec")
    for i in range(4):
        m.text(amps, i*24, f"aw882xx_smartpa.4-00{52+i:x}")
        m.text(amps, i*24+16, f"aw882xx-aif-4-{52+i:x}")
    m.text(codec, 0, "lpass-cdc")
    m.text(codec, 16, "tx_macro_tx1")
    m.text(codec, 72, "wcd939x_codec")
    m.text(codec, 88, "wcd939x_cdc")
    return {"tdm_components": 4, "wcd939x_capture_link": True}


def field(m, key, fmt):
    section, offset = m.objects[key]
    return struct.unpack_from("<"+fmt, m.region(section), offset)


def macro(data, va=False):
    text = b"smic_mux_text"
    names = [f"{'va' if va else 'tx'}_smic{i}_enum".encode() for i in range(2)]
    m = module(data, {text: 104, b"adc_mux_text": 16 if va else 24, names[0]: 112, names[1]: 112})
    m.text(b"adc_mux_text", 8, "SWR_MIC")
    m.text(text, 0, "ZERO")
    for i in range(12):
        m.text(text, 8*(i+1), f"SWR_MIC{i}")
    for i, name in enumerate(names):
        check(m.target(name, 16) == m.objects[text] and
              field(m, name, "4I") == ((0x3100 if va else 0x100) + 8*i, 0, 13, 15), "mux_index")
    return {"source_options": 12, "dec_mux_pairs": 2}


def wcd(data):
    labels, ids = b"tx_master_ch_text", b"swr_master_ch_map"
    sizes = {labels: 120, ids: 60}
    for adc in range(1, 5):
        sizes[f"adc{adc}_mux_text".encode()] = 48 if adc <= 2 else 40
        sizes[f"adc{adc}_enum".encode()] = 112
    m = module(data, sizes)
    values = field(m, ids, "15I")
    for slot in range(12):
        m.text(labels, (slot+2)*8, f"SWRM_TX{1+slot//4}_CH{1+slot%4}")
        check(values[slot+2] == 46 + slot, "wcd_master_channel")
    for adc in range(1, 5):
        table, enum = f"adc{adc}_mux_text".encode(), f"adc{adc}_enum".encode()
        pins = [1,2,3,4,5] if adc <= 2 else [1,3,4,5]
        check(m.target(enum, 16) == m.objects[table] and
              field(m, enum, "4I") == (0x3127 + (adc-1)//2, 0 if adc%2 else 0x303, len(pins)+1, 7),
              "adc_selector")
        for index, mic in enumerate(pins, 1):
            m.text(table, index*8, f"CH{adc}_AMIC{mic}")
    return {"analog_muxes": 4, "master_channels": 12}


def amp(data):
    module(data, {b"aw_pid_2113_reg_access": 128})
    return {"pid_2113_table": True}


def acf(data):
    tool = runpy.run_path(str(ROOT / "tools/muyu-audio-acf.py"))
    profiles, _ = tool["parse"](data)
    pairs = [(0x34e8,0x3222), (0x38e8,0x3001), (0x34e8,0x3121), (0x38e8,0x3331)]
    slots = []
    for i, expected in enumerate(pairs):
        regs = dict(profiles[i, 0])
        check((regs.get(6), regs.get(7)) == expected, "acf_tdm_control")
        slots.append((regs[7] >> 8) & 3)
    return {"profile0_slot_by_amp": slots}


def amp_state(data):
    parts = re.split(rb"(?m)^=== /sys/bus/i2c/devices/4-00(3[4-7]) ===\s*$", data)
    check(len(parts) == 9 and len(set(parts[1::2])) == 4, "amp_state_nodes")
    for body in parts[2::2]:
        check(b"monitor enable: 1" in body and b"reg:0x00=0x2113" in body, "amp_state")
    return {"observed_chips": 4, "monitor_enabled": 4}


def mic_log(data):
    fields = dict(re.findall(rb"\b(returned|errors|dropped|frames|nonzero|peak|clipped|clkUndo|graphUndo)=(\d+)\b",
                             data))
    check(len(data.splitlines()) == 1 and len(fields) == 9, "mic_summary")
    stats = {k.decode(): int(v) for k, v in fields.items()}
    check(stats["returned"] > 0 and stats["frames"] == stats["returned"] * 240 * 2 and
          stats["nonzero"] <= stats["frames"] and stats["peak"] <= 32768 and
          stats["clipped"] <= stats["nonzero"], "legacy_counters")
    # Only a bound conditional on this two-channel interleaving, not proof
    # of independent microphones, left/right orientation or sample quality.
    frames = stats["frames"] // 2
    return {"counts": stats, "if_stereo_frames": frames,
            "if_stereo_min_nonzero_per_lane": max(0, stats["nonzero"]-frames)}


def verify_model(model, project, paths):
    check(isinstance(model, dict) and model.keys() == {"project", *ROUTES}, "model_names")
    for name, rows in model.items():
        check(isinstance(rows, list) and all(isinstance(r, list) and len(r) == 7 and
              all(type(n) is int for n in r) for r in rows), "model_fields")
        check(rows == (project if name == "project" else paths[name]), "model_layout")
    return {"compared_layouts": len(model), "physical_mapping_verified": False}


def self_test():
    def reject(fn, *args):
        try:
            fn(*args)
        except Mismatch:
            return
        raise Mismatch("negative_case")

    # Independent control names and routing choices, not saved XML.
    source = ET.Element("mixer")
    layouts = {}
    for name, rows in ROUTES.items():
        p = ET.SubElement(source, "path", name=name)
        prefix = "VA" if name.startswith("va-") else "TX"
        controls_ = {}
        for pin, adc, dec, smic in rows:
            controls_[f"ADC{adc} MUX"] = f"CH{adc}_AMIC{pin}"
            controls_[f"ADC{adc} ChMap"] = f"SWRM_TX{1+smic//4}_CH{1+smic%4}"
            controls_[f"ADC{adc}_MIXER Switch"] = "1"
            controls_[f"AMIC{pin}_MIXER Switch"] = "1"
            controls_[f"{prefix} SMIC MUX{dec}"] = f"SWR_MIC{smic}"
            controls_[f"{prefix} DEC{dec} MUX"] = "SWR_MIC"
            controls_[f"{prefix}_AIF1_CAP Mixer DEC{dec}"] = "1"
        for key, value in controls_.items():
            ET.SubElement(p, "ctl", name=key, value=value)
        layouts[name] = parse_lanes(source, name)
    model = {name: lane_table(rows) for name, rows in ROUTES.items()}
    current = lane_table(PROJECT)
    verify_model(dict(model, project=current), current, layouts)
    reject(verify_model, dict(model, project=current[::-1]), current, layouts)
    reject(verify_model, dict(model, project=layouts["va-mic-dmic"]), current, layouts)
    for original, wrong in ((b"SWR_MIC4", b"SWR_MIC0"), (b"SWRM_TX2_CH1", b"SWRM_TX2_CH2"),
                            (b"TX DEC2 MUX", b"TX DEC3 MUX"), (b"AMIC1_MIXER", b"AMIC2_MIXER")):
        reject(parse_lanes, xml(ET.tostring(source).replace(original, wrong, 1)), "handset-dmic-endfire")
    counters = b"returned=2 errors=0 dropped=0 frames=960 nonzero=940 peak=32 clipped=0 clkUndo=0 graphUndo=0"
    check(mic_log(counters)["if_stereo_min_nonzero_per_lane"] == 460, "counter_bound")
    reject(mic_log, counters.replace(b"940", b"961"))
    reject(mic_log, counters.replace(b"960", b"480"))
    reject(mic_log, counters + b"\n" + counters)
    return "passed"


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Mismatch("arguments")


def main():
    parser = Parser(description=__doc__, allow_abbrev=False)
    parser.add_argument("--root", type=Path)
    parser.add_argument("--self-test", action="store_true")
    for key, label in {**FILES, **EXTRA}.items():
        parser.add_argument("--"+key.replace("_", "-"), type=Path, help=label)
    args = parser.parse_args()
    result = {}
    if args.self_test:
        result["synthetic"] = self_test()
    paths = {name: lane_table(rows) for name, rows in ROUTES.items()}
    project = lane_table(PROJECT)
    funcs = {"policy": policy, "resource": resource, "mixer": mixer, "overlay": overlay,
             "dynamic": dynamic, "kv": graph, "card": card, "machine": machine,
             "tx_macro": macro, "va_macro": lambda d: macro(d, True), "wcd": wcd, "amp": amp,
             "acf": acf, "dts": dts, "board": board, "amp_state": amp_state, "mic_log": mic_log}
    for key, fn in funcs.items():
        path = getattr(args, key)
        if args.root and key in FILES:
            check(not path, "ambiguous_path")
            path = args.root / FILES[key]
        if not path:
            continue
        item = fn(read(path, key == "mic_log"))
        if key == "overlay":
            paths = item
            item = {"capture_paths": len(paths), "amp_channels_by_label_tl_tr_bl_br": [0,1,3,2]}
        elif key == "board":
            project = item
            item = {"capture_lanes": len(project), "tdm_bit_clock": 6144000}
        result[key] = item
    if args.model_report:
        result["model"] = verify_model(json.loads(read(args.model_report)), project, paths)
        result["model"]["parsed_stock_controls"] = "overlay" in result
        result["model"]["parsed_board"] = "board" in result
    check(result, "explicit_input_required")
    result["measured_echo_delay"] = False
    print(json.dumps(result, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except Mismatch as error:
        sys.exit("Audio route check failed, " + str(error))
    except (ValueError, OSError, KeyError, IndexError, TypeError, ImportError, ET.ParseError, struct.error):
        sys.exit("Audio route check failed, unreadable or mismatched configuration")
