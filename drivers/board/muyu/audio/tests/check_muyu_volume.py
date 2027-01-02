#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""O81 media-volume evidence and offline gain comparisons. No playback or device access.

--rom reads the four prefixed XML snapshots. --root reads partition-relative
files including the build properties and pins the source binaries used in
the static analysis. --summary and --live-props accept saved text only.
"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import stat
import sys
from xml.etree import ElementTree as ET

XML = ("odm/etc/audio_policy_engine_stream_volumes.xml",
       "odm/etc/audio_policy_engine_default_stream_volumes.xml",
       "vendor/etc/audio_policy_volumes.xml", "vendor/etc/default_volume_tables.xml")
NAME = "DEFAULT_DEVICE_CATEGORY_SPEAKER_VOLUME_CURVE"
GENERIC = [(1,-5800), (20,-4000), (60,-1700), (100,0)]
# Identify the exact offline analysis inputs. A digest comparison only
# identifies the build; it cannot prove which library ran on a device.
PINS = {
    "system/system/lib64/libaudiopolicyengineconfigurable.so": "bb8d302e91e1c480ac9856c22c229d795af4fff5205dbcb93f0f6bb14d844917",
    "system/system/lib64/libaudiopolicyenginedefault.so": "93f2fdd526d79a1ce7d984a1222b78d1b96db035c540b023ad13c5c8d31ecdf9",
    "system/system/lib64/libaudiopolicymanagerdefault.so": "891a5e35785001954459b568f3f9bf96907641e5ffcccaca5571a45180b8e5e2",
    "system_ext/lib64/libaudiopolicymanagerimpl.so": "f3a9aed6909c4bf2c303e6f09e80d7f9e6d9a0081cf560cf82fd4c4f0f312974",
    "system/system/framework/services.jar": "e9b5785fa0f07636361e13d1b6aa53a872e38239ac9e97412fd8bd3232969a71",
    "system_ext/framework/miui-services.jar": "14a8596bc4f45cea84003887a7d1b3ec8dd5ab338b52d1e1ee49aa9e9a309650",
}


class Mismatch(ValueError):
    pass


def check(condition, reason):
    if not condition:
        raise Mismatch(reason)


def read(path, pin=False, summary=False):
    before = os.lstat(path)
    ceiling = (48 if pin else 4) << 20
    check(stat.S_ISREG(before.st_mode) and 0 < before.st_size <= ceiling, "input_file")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as f:
        info = os.fstat(fd)
        check(os.path.samestat(info, before) and stat.S_ISREG(info.st_mode), "file_changed")
        if summary:
            # Retain only volume indices, never package or player history.
            records = []
            keep = False
            while f.tell() < before.st_size:
                line = f.readline(before.st_size - f.tell())
                check(line, "file_changed")
                line = line.strip()
                if not line or line.startswith(b"- "):
                    keep = line in (b"- STREAM_MUSIC:", b"- VOLUME GROUP music:")
                if keep and line.startswith((b"- ", b"Min:", b"Max:", b"Current:", b"Volume Group:")):
                    records.append(line)
            value = b"\n".join(records)
        elif pin:
            digest = hashlib.sha256()
            while f.tell() < before.st_size:
                chunk = f.read(min(1 << 20, before.st_size-f.tell()))
                check(chunk, "file_changed")
                digest.update(chunk)
            value = digest.hexdigest()
        else:
            value = f.read(before.st_size+1)
            check(len(value) == before.st_size, "file_changed")
        end = os.fstat(fd)
        check(before.st_size == end.st_size and before.st_mtime_ns == end.st_mtime_ns, "file_changed")
        return value


def xml(data):
    check(not any(x in data for x in (b"\0", b"<!ENTITY", b"<!DOCTYPE")), "xml_type")
    return ET.fromstring(data)


def one(rows, label):
    rows = list(rows)
    check(len(rows) == 1, label)
    return rows[0]


def points(node):
    rows = []
    for p in node.findall("point"):
        pair = (p.text or "").split(",")
        check(len(pair) == 2, "point")
        x, y = map(int, pair)
        check(0 <= x <= 150 and -75800 <= y <= 0 and
              (not rows or (x > rows[-1][0] and y >= rows[-1][1])), "point_order")
        rows.append((x, y))
    check(len(rows) >= 2, "curve_size")
    return rows


def attenuation(curve, x):
    # Exact silence uses no finite dB value.
    if x <= 0:
        return None
    if x >= curve[-1][0]:
        return curve[-1][1]/100
    for (lo, a), (hi, b) in zip(curve, curve[1:]):
        if x <= hi:
            return (a + (b-a)*(x-lo)/(hi-lo))/100
    raise Mismatch("curve_range")


def media_index(i, maximum=150, extra=10):
    # O81 speaker-only conditional SuperVolume branch. A separate grade
    # does not change the maximum delivered to the ordinary curve.
    check(maximum == 150 and extra == 10 and 0 <= i <= 160, "music_index")
    stride = maximum // 15
    regular = min(i, maximum)
    return min(150, regular * 151 // maximum), max(0, i-maximum) // stride


def music_curve(data):
    group = one(xml(data).findall("volumeGroup[name='music']"), "music_group")
    check(group.findtext("indexMin") == "0" and group.findtext("indexMax") == "15", "group_metadata")
    selected = one(group.findall("volume[@deviceCategory='DEVICE_CATEGORY_SPEAKER']"), "speaker_curve")
    check(not selected.get("ref"), "unexpected_reference")
    curve = points(selected)
    serial = "\n".join(f"{x},{y}" for x, y in curve).encode("ascii")
    check(len(curve) == 26 and hashlib.sha256(serial).hexdigest() ==
          "600e86d8a27e2ffbba850765a222ec144c246421ec869d4e775bf60c06025649", "odm_curve_version")
    return curve


def compare(curve):
    # Mathematical comparison only. Round half up onto the ordinary
    # speaker index. Do not normalize peaks or include SuperVolume.
    rows = []
    for p in range(1, 101):
        index = (p*150 + 50)//100
        x, grade = media_index(index)
        check(not grade, "unexpected_boost")
        actual = attenuation(curve, x)
        base = attenuation(GENERIC, p)
        rows.append((p, index, actual, actual-base))
    higher = max(rows, key=lambda r: r[3])
    lower = min(rows, key=lambda r: r[3])
    return {"ordinary_points": len(curve), "ordinary_max": 150,
            "index_100_db": attenuation(curve, 100), "index_150_db": attenuation(curve, 150),
            "grade_at_160_if_eligible": media_index(160)[1],
            "comparison": {"louder_steps": sum(x[3] > 0 for x in rows),
                           "largest_db_delta": round(higher[3], 6), "largest_at_percent": higher[0],
                           "smallest_db_delta": round(lower[3], 6), "smallest_at_percent": lower[0],
                           "odm_db_by_percent": {str(p): round(v, 6) for p, _, v, _ in rows
                                                 if p in (1, 10, 20, 50, 75, 90, 100)}}}


def curves(root, flat):
    files = [read(root / (name.replace("/etc/", "_") if flat else name)) for name in XML]
    for defaults in (files[1], files[3]):
        ref = one(xml(defaults).findall(f"reference[@name='{NAME}']"), "speaker_reference")
        check(points(ref) == GENERIC, "generic_curve")
    speaker = one(xml(files[2]).findall("volume[@stream='AUDIO_STREAM_MUSIC']"
                                      "[@deviceCategory='DEVICE_CATEGORY_SPEAKER']"), "vendor_speaker")
    check(speaker.get("ref") == NAME, "vendor_reference")
    return compare(music_curve(files[0]))


def q15(db):
    return 0 if db is None else math.floor(32767 * 10**(db/20) + 0.5)


def host(data):
    text = data.decode()
    table = one(re.findall(r"\bgain\[101\]\s*=\s*\{([^{}]+)\}", text), "host_table")
    values = [int(x.strip()) for x in table.split(",") if x.strip()]
    check(values == [q15(attenuation(GENERIC, i)) for i in range(101)], "host_gain")
    return {"generic_curve_q15_matches": len(values)}


def props(data, live):
    for key, value in (("volume_super_index_add", 10), ("volume_super_streamtype", 8),
                       ("volume_super_percent", 200)):
        name = "ro.vendor.audio." + key
        row = f"[{name}]: [{value}]" if live else f"{name}={value}"
        check(data.decode().splitlines().count(row) == 1, "super_property")
    return {"extra": 10, "stream_mask": 8, "percent_property": 200}


def check_build(root):
    vendor = read(root/"vendor/build.prop").decode().splitlines()
    for entry in ("ro.config.media_vol_steps=150", "ro.config.media_vol_default=100",
                  "ro.vendor.audio.policy.engine.odm=true"):
        check(vendor.count(entry) == 1, "media_property")
    cfg = xml(read(root/"odm/etc/audio_policy_engine_configuration_mi.xml"))
    includes = {item.get("href") for item in cfg if item.tag.endswith("}include")}
    check({"audio_policy_engine_product_strategies.xml", "audio_policy_engine_stream_volumes.xml",
           "audio_policy_engine_default_stream_volumes.xml"} <= includes, "policy_include")
    strategy = xml(read(root/"odm/etc/audio_policy_engine_product_strategies.xml"))
    check(strategy.find(".//AttributesGroup[@streamType='AUDIO_STREAM_MUSIC'][@volumeGroup='music']")
          is not None, "media_strategy")
    for name, expected in PINS.items():
        check(read(root/name, pin=True) == expected, "unrecognized_build")
    return {"source_files_pinned": len(PINS), "configured_max": 150, "configured_default": 100,
            "super": props(read(root/"product/etc/build.prop"), False)}


def levels(data):
    blocks = re.split(r"(?m)^- (?:STREAM_MUSIC|VOLUME GROUP music):$", data.decode())
    check(len(blocks) == 3, "volume_blocks")
    for block, maximum in zip(blocks[1:], (150, 160)):
        check(re.findall(r"(?m)^Min: (\d+)$", block) == ["0"] and
              re.findall(r"(?m)^Max: (\d+)$", block) == [str(maximum)], "volume_max")
    check("Volume Group: music" in blocks[1], "volume_group")
    index = int(one(re.findall(r"(?m)^Current: 2 \(speaker\): (\d+)\b", blocks[1]), "speaker_index"))
    x, grade = media_index(index)
    return {"stream_max": 150, "group_max": 160, "speaker_index": index,
            "ordinary_curve_index": x, "conditional_grade": grade}


def self_test():
    def reject(fn, *args):
        try:
            fn(*args)
        except Mismatch:
            return
        raise Mismatch("self_test_negative_case")

    # Artificial shape exercises interpolation independently of the ODM XML.
    curve = points(xml(b"<v><point>0,-75800</point><point>1,-7000</point>"
                       b"<point>99,-2200</point><point>101,-1800</point><point>150,-50</point></v>"))
    check(attenuation(curve, 100) == -20 and attenuation(curve, 151) == -0.5, "interpolation")
    check(q15(attenuation(curve, 0)) == 0 and q15(0) == 32767, "endpoints")
    check(all(media_index(i) == (min(i, 150), int(i == 160)) for i in range(161)), "boost_boundary")
    reject(media_index, 161)
    reject(points, xml(b"<v><point>1,-5000</point><point>1,0</point></v>"))
    reject(points, xml(b"<v><point>0,0</point><point>100,-1</point></v>"))
    fake = (b"- STREAM_MUSIC:\nMin: 0\nMax: 150\nCurrent: 2 (speaker): 88\nVolume Group: music\n"
            b"- VOLUME GROUP music:\nMin: 0\nMax: 160\n")
    check(levels(fake)["ordinary_curve_index"] == 88, "synthetic_summary")
    reject(levels, fake.replace(b"160", b"150"))
    reject(levels, fake.replace(b"150", b"100"))
    reject(host, b"gain[101] = {1,2,3}")
    return "passed"


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Mismatch("arguments")


def main():
    p = Parser(description=__doc__, allow_abbrev=False)
    p.add_argument("--self-test", action="store_true")
    source = p.add_mutually_exclusive_group()
    source.add_argument("--rom", type=Path, help="four prefixed odm_*.xml and vendor_*.xml snapshots")
    source.add_argument("--root", type=Path, help="already extracted O81 partitions (including system/system)")
    p.add_argument("--summary", type=Path, help="saved android-z64/audio/summary.txt")
    p.add_argument("--live-props", type=Path, help="saved android-z63/props_full_filtered.txt")
    p.add_argument("--header", type=Path, help="existing output/OutputVolume.h")
    a = p.parse_args()
    out = {}
    if a.self_test:
        out["synthetic"] = self_test()
    if a.rom or a.root:
        out["xml"] = curves(a.rom or a.root, bool(a.rom))
    if a.root:
        out["static_build"] = check_build(a.root)
    if a.summary:
        out["snapshot"] = levels(read(a.summary, summary=True))
    if a.live_props:
        out["live_flags"] = props(read(a.live_props), True)
    if a.header:
        out["host"] = host(read(a.header))
    check(out, "explicit_input_required")
    out["actual_loudness_measured"] = False
    print(json.dumps(out, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except Mismatch as exc:
        sys.exit("Volume check failed, " + str(exc))
    except (OSError, ValueError, ET.ParseError, LookupError):
        sys.exit("Volume check failed, unreadable input")
