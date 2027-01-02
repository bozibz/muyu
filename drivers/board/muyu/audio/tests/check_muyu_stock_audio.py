#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Audit the O81 OS4.0.4.0.XOYCNXM factory audio inputs, without mounting images.

--images accepts the original directory with super.img and dspso.bin. Requires
dump.erofs and 7z. --root accepts an existing extraction with partition names,
system/system and adsp at the root. Neither option looks for a device.
"""
import argparse
from bisect import bisect_right
import hashlib
import io
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile

import check_muyu_audio_routes as routes
import check_muyu_voice_processing as voice
import check_muyu_volume as volume

HERE = Path(__file__).resolve().parent
AUDIO = HERE.parent
IMAGES = {
    "super.img": (11073530364, "94b121a1287336396d67b7ae0f47409acd56d2eada70cefde81e4fc665deab76"),
    "dspso.bin": (67108864, "2a3f567cabb4968c105ef465bcbc6f8a5fc78ff2b20c7f883bbb7027df6f9c6a"),
}
DSP = ["ans_module.so.1", "ffecns_module_VUI_viii.so.1"] + [
    name + "_module_fvxiii.so.1" for name in voice.DSP if name not in ("ans", "ffecns")
]
DAX = "odm/etc/dolby/dax-default.xml"
VENDOR_DAX = "vendor/etc/dolby/dax-default.xml"
ACDB = "odm/etc/acdbdata/Forte/Forte_acdb_cal.acdb"
HDR = "system_ext/etc/hdr_config"
VOICE = {
    "effects": "vendor/etc/audio/sku_cliffs/audio_effects.xml",
    "system-effects": "system/system/etc/audio_effects.xml",
    "props": "vendor/build.prop", "rm": routes.FILES["resource"],
    "policy": routes.FILES["policy"], "mixer": routes.FILES["overlay"],
    "hal": "vendor/lib64/hw/audio.primary.pineapple.so",
    "pal": "vendor/lib64/libar-pal.so", "qcom": "vendor/lib64/soundfx/libqcomvoiceprocessing.so",
    "acdb": ACDB, "kv": routes.FILES["kv"],
}


def inputs():
    files = {DAX, VENDOR_DAX, ACDB, "odm/etc/audio/misoundsa_spk_config.bin",
             "odm/etc/audio_policy_engine_configuration_mi.xml",
             "odm/etc/audio_policy_engine_product_strategies.xml", "product/etc/build.prop",
             *routes.FILES.values(), *VOICE.values(), *volume.XML, *volume.PINS}
    for mode in ("game", "video", "sva"):
        for suffix in ("", "_powersave"):
            files.add(f"odm/etc/audio/misound_res_spk_power_{mode}{suffix}.bin")
    for camera in ("none", "main", "selfie"):
        for orientation in ("pt", "ls", "inv_pt", "inv_ls"):
            for key, (name, _) in voice.FILES.items():
                if key.startswith("hdr_"):
                    files.add(f"{HDR}/{camera}_{orientation}/{name}")
    return sorted(files)


def check(condition, message="invalid O81 image metadata"):
    if not condition:
        raise ValueError(message)


def checked_file(path):
    size, expected = IMAGES[path.name]
    info = path.lstat()
    check(stat.S_ISREG(info.st_mode) and info.st_size == size, "wrong image size or type")
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    stream = os.fdopen(fd, "rb")
    try:
        check(os.path.samestat(info, os.fstat(fd)))
        check(hashlib.file_digest(stream, "sha256").hexdigest() == expected, "different image build")
        stream.seek(0)
        return stream
    except BaseException:
        stream.close()
        raise


class Sparse:
    """Only the raw, fill and skip records present in the pinned factory super image."""
    def __init__(self, stream):
        self.stream = stream
        self.ranges = []
        self.starts = []
        stream.seek(0, 2)
        length = stream.tell()
        stream.seek(0)
        magic, major, minor, hs, cs, bs, blocks, count, _ = struct.unpack("<I4H4I", stream.read(28))
        check((magic, major, minor, hs, cs, bs) == (0xed26ff3a, 1, 0, 28, 12, 4096))
        check(0 < count <= 4096 and 0 < blocks <= 3_000_000)
        self.size = blocks * bs
        start = 0
        for _ in range(count):
            kind, _, n, span = struct.unpack("<2H2I", stream.read(cs))
            data = {0xcac1: n * bs, 0xcac2: 4, 0xcac3: 0}.get(kind)
            check(n and data is not None and data == span - cs and stream.tell() + data <= length)
            self.starts.append(start)
            self.ranges.append((start + n * bs, kind, stream.tell()))
            stream.seek(data, 1)
            start += n * bs
        check(stream.tell() == length and start == self.size)

    def read(self, pos, size):
        check(0 <= size <= 4 << 20 and 0 <= pos <= self.size - size)
        result = []
        while size:
            i = bisect_right(self.starts, pos) - 1
            end, kind, payload = self.ranges[i]
            offset = pos - self.starts[i]
            n = min(size, end - pos)
            if kind == 0xcac1:
                self.stream.seek(payload + offset)
                chunk = self.stream.read(n)
            elif kind == 0xcac2:
                self.stream.seek(payload)
                fill = self.stream.read(4)
                check(len(fill) == 4)
                shift = offset % 4
                chunk = (fill * (n // 4 + 2))[shift:shift+n]
            else:
                chunk = bytes(n)
            check(len(chunk) == n)
            result.append(chunk)
            size -= n
            pos += n
        return b"".join(result)

    def partitions(self):
        geo = self.read(4096, 52)
        check(struct.unpack_from("<I", geo)[0] == 0x616c4467)
        check(struct.unpack_from("<3I", geo, 40) == (65536, 3, 4096))
        meta = self.read(12288, 65536)
        check(struct.unpack_from("<IHHI", meta) == (0x414c5030, 10, 2, 256))

        def rows(index, fmt):
            offset, n, stride = struct.unpack_from("<3I", meta, 80 + 12 * index)
            start = 256 + offset
            check(stride == struct.calcsize(fmt) and start + n * stride <= len(meta))
            return list(struct.iter_unpack(fmt, meta[start:start+n*stride]))

        extents = rows(1, "<QIQI")
        result = {}
        for label, _, first, count, _ in rows(0, "<36s4I"):
            name = label.rstrip(b"\0").decode("ascii")
            if not count:
                continue
            check(name.endswith("_a") and name[:-2] not in result and count == 1 and first < len(extents))
            sectors, kind, sector, source = extents[first]
            check(kind == source == 0 and 0 < sectors and (sector + sectors) * 512 <= self.size)
            result[name[:-2]] = sector * 512, sectors * 512
        return result


def extract(images, root):
    erofs, seven = shutil.which("dump.erofs"), shutil.which("7z") or shutil.which("7zz")
    check(erofs and seven, "image inspection requires dump.erofs and 7z or 7zz")
    needed = inputs()
    with checked_file(images / "super.img") as stream:
        image = Sparse(stream)
        partitions = image.partitions()
        check(shutil.disk_usage(root).free > max(v[1] for v in partitions.values()) + (512 << 20),
              "need about 6.5 GB of temporary space")
        # Only a single partition exists at a time. No mount or executable from
        # the image is used. All output paths come from a fixed local list.
        for partition in sorted({name.split("/")[0] for name in needed}):
            begin, size = partitions[partition]
            check(image.read(begin + 1024, 4) == bytes.fromhex("e2e1f5e0"))
            scratch = root / "partition.img"
            with scratch.open("xb") as out:
                block = 4 << 20
                for pos in range(0, size, block):
                    out.write(image.read(begin + pos, min(block, size-pos)))
            for relative in needed:
                if not relative.startswith(partition + "/"):
                    continue
                member = relative[len(partition):]
                dest = root / relative
                dest.parent.mkdir(parents=True, exist_ok=True)
                with dest.open("xb") as out:
                    subprocess.run([erofs, "--cat", "--path=" + member, str(scratch)],
                                   stdout=out, stderr=subprocess.DEVNULL, timeout=60, check=True)
            scratch.unlink()
    scratch = root / "dspso.bin"
    with checked_file(images / "dspso.bin") as src, scratch.open("xb") as out:
        shutil.copyfileobj(src, out)
    (root / "adsp").mkdir()
    for name in DSP:
        with (root / "adsp" / name).open("xb") as out:
            subprocess.run([seven, "x", "-so", str(scratch), "adsp/" + name], stdout=out,
                           stderr=subprocess.DEVNULL, timeout=60, check=True)
    scratch.unlink()


def audit(root, model):
    def run(name, *args):
        command = [sys.executable, "-B", str(HERE / (name + ".py")), "--self-test", *args]
        p = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True, timeout=120)
        check(p.returncode == 0, name + " failed")
        return json.loads(p.stdout)

    files = inputs() + ["adsp/" + name for name in DSP]
    for item in files:
        check(stat.S_ISREG((root / item).lstat().st_mode), "missing regular input")
    kv = root / routes.FILES["kv"]
    options = ["--model-report", model] if model else []
    result = {
        "routes": run("check_muyu_audio_routes", "--root", root, "--board",
                      routes.ROOT / "boards/muyu/board.toml", *options),
        "volume": run("check_muyu_volume", "--root", root, "--header", AUDIO / "output/OutputVolume.h"),
        "amplifiers": run("check_muyu_amplifiers", "--acf", root / routes.FILES["acf"],
                          "--driver", root / routes.FILES["amp"], "--acdb", root / ACDB),
        "playback_graph": run("check_muyu_playback_graph", "--acdb", root / ACDB,
                              "--kv", kv, "--profiles", root / "odm/etc/audio"),
        "profile": run("fit_muyu_speaker", "--tuning", root / DAX, "--vendor", root / VENDOR_DAX,
                       "--header", AUDIO / "MuyuSpeakerEq.h"),
    }
    args = [value for k, name in VOICE.items() for value in ("--" + k, root / name)]
    for name in DSP:
        args.extend(("--dsp", root / "adsp" / name))
    result["voice"] = run("check_muyu_voice_processing", "--hdr-folders", root / HDR, *args)["checks"]
    graph = result["playback_graph"]["playback"]
    speech = result["voice"]
    check(graph["tdm_channels"] == result["profile"]["odm"]["outputs"]["speaker"] == 4)
    check(graph["tdm_masks"] == [1, 3, 7, 15] and speech["acdb"]["tx_dma_masks"] == [4, 6, 14, 30])
    check(graph["sktune_bytes"] == result["amplifiers"]["acdb"]["bytes"])
    check(speech["kv"]["speaker_voip_tx"]["default"] == "ad00000d" and
          speech["acdb"]["variants"]["Endfire"]["tx_alias"] == 93 and
          speech["rm"]["speaker_voip_mics"] == len(speech["mixer"]["speaker_voip_dec"]) == 3)
    check(set(speech["dsp"]) == voice.DSP.keys() and speech["hdr_folders"]["files"] == 72)
    return dict(build="OS4.0.4.0.XOYCNXM", input_count=len(files), runtime_verified=False, checks=result)


def self_test():
    def reject(fn, *args):
        try:
            fn(*args)
        except (ValueError, struct.error):
            return
        raise ValueError("bad sparse input accepted")

    header = struct.pack("<I4H4I", 0xed26ff3a, 1, 0, 28, 12, 4096, 3, 3, 0)
    payload = (header + struct.pack("<2H2I", 0xcac1, 0, 1, 4108) + b"z"*4096 +
               struct.pack("<2H2I", 0xcac2, 0, 1, 16) + b"abcd" +
               struct.pack("<2H2I", 0xcac3, 0, 1, 12))
    image = Sparse(io.BytesIO(payload))
    check(image.read(4093, 4105) == b"zzz" + b"abcd"*1024 + bytes(6))
    check(image.read(4097, 6) == b"bcdabc")
    reject(image.read, 4096*3, 1)
    reject(image.read, -1, 1)
    reject(image.partitions)
    for data in (payload[:-1], payload + b"!", bytes(28), payload[:28] + bytes(12) + payload[40:]):
        reject(Sparse, io.BytesIO(data))
    check(len(DSP) == len(set(DSP)) == 10)
    check(all(".." not in Path(x).parts and not Path(x).is_absolute() for x in inputs()))
    return "passed"


def main():
    p = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    group = p.add_mutually_exclusive_group(required=True)
    group.add_argument("--root", type=Path)
    group.add_argument("--images", type=Path)
    group.add_argument("--self-test", action="store_true")
    group.add_argument("--list-inputs", action="store_true")
    p.add_argument("--model-report", type=Path, help="optional output of mic_route_host --json")
    args = p.parse_args()
    try:
        if args.self_test:
            result = dict(synthetic=self_test())
        elif args.list_inputs:
            result = inputs() + ["adsp/" + name for name in DSP]
        elif args.root:
            result = audit(args.root, args.model_report)
        else:
            with tempfile.TemporaryDirectory(prefix="muyu-o81-audio-") as tmp:
                root = Path(tmp)
                extract(args.images, root)
                result = audit(root, args.model_report)
    except (KeyError, ValueError, OSError, struct.error, subprocess.SubprocessError) as exc:
        message = str(exc) if type(exc) is ValueError else "check explicit inputs and local tools"
        print(json.dumps(dict(error=message)), file=sys.stderr)
        return 1
    print(json.dumps(result, sort_keys=True, allow_nan=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())
