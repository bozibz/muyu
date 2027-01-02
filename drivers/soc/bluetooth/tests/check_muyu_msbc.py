#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""In-memory mSBC interoperability probes. No recordings, devices or audio files.

--self-test tests the checker alone. --ffmpeg PATH uses FFmpeg's SBC encoder
in mSBC mode and its SBC decoder. The optional trusted --transport PATH program
receives 57*N bytes on stdin and must return exactly the same payload on stdout.
"""
import argparse
import array
import json
import math
import os
from pathlib import Path
import random
import stat
import subprocess
import sys

RATE = 16000
SAMPLES = 120
WIDTH = 57
FRAMES = 80
COUNT = FRAMES * SAMPLES


class Mismatch(ValueError):
    pass


def check(ok, reason):
    if not ok:
        raise Mismatch(reason)


def stimulus(seed, weight):
    """Two independent, non-periodic, band-limited noise sequences."""
    rng = random.Random(seed)
    low = baseline = 0
    out = []
    for _ in range(COUNT):
        low = (weight * low + rng.randrange(-30000, 30001)) // (weight + 1)
        baseline = (31 * baseline + low) // 32
        out.append(low - baseline)
    check(max(map(abs, out)) < 32767, "stimulus_range")
    return out


def pcm(value):
    samples = array.array("h", value)
    check(samples.itemsize == 2 and len(samples) == COUNT, "pcm_extent")
    if sys.byteorder != "little":
        samples.byteswap()
    return samples.tobytes() if isinstance(value, list) else samples.tolist()


def crc8(fields):
    crc = 0x0f
    for octet in fields:
        crc ^= octet
        for _ in range(8):
            crc = ((crc << 1) ^ (0x1d if crc & 0x80 else 0)) & 255
    return crc


def check_frames(data):
    check(len(data) == FRAMES * WIDTH, "encoded_extent")
    for i in range(0, len(data), WIDTH):
        f = data[i:i+WIDTH]
        check(f[:3] == b"\xad\0\0", "msbc_sync")
        check(crc8(f[1:3] + f[4:8]) == f[3], "msbc_header_crc")
        check(not (f[-1] & 3), "msbc_padding")


def returned(original, result):
    check_frames(result)
    check(result == original, "transport_changed_payload")


def compare(source, decoded):
    check(len(source) == len(decoded) == COUNT, "sample_count")
    check(max(map(abs, decoded)) < 32767, "clipped")
    # A pure delay must not change polarity, channel, or the number of frames.
    def measure(delay, start, end):
        x, y = source[start:end], decoded[start+delay:end+delay]
        a = sum(v*v for v in x)
        b = sum(v*v for v in y)
        if not a or not b:
            return 0.0, 0.0
        return sum(u*v for u, v in zip(x, y)) / math.sqrt(a*b), b/a

    # Search beyond one codec frame so an excessive delay cannot be
    # silently reported as an in-budget local maximum.
    corr, delay = max((measure(lag, 0, COUNT-lag)[0], lag) for lag in range(2*SAMPLES))
    check(0 < delay < SAMPLES, "codec_delay")
    check(corr >= 0.90, "low_correlation")
    worst = 1.0
    for start in range(0, COUNT, COUNT//5):
        local, energy = measure(delay, start, min(start+COUNT//5, COUNT-delay))
        check(0.5 <= energy <= 1.5 and local >= 0.85, "window_distortion")
        worst = min(worst, local)
    return {"delay_samples": delay, "correlation": round(corr, 6), "min_window": round(worst, 6)}


def executable(path):
    resolved = Path(path).resolve(strict=True)
    check(stat.S_ISREG(resolved.stat().st_mode) and os.access(resolved, os.X_OK), "not_executable")
    return str(resolved)


def pipe(command, data, stage):
    env = os.environ.copy()
    env.pop("FFREPORT", None)
    result = subprocess.run(command, input=data, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL,
                            timeout=15, env=env)
    check(result.returncode == 0, stage)
    return result.stdout


def probe(ffmpeg, transport):
    common = [executable(ffmpeg), "-hide_banner", "-nostdin", "-nostats", "-v", "error", "-xerror",
              "-protocol_whitelist", "pipe", "-threads", "1"]
    encode = common + ["-f", "s16le", "-ar", str(RATE), "-ac", "1", "-i", "pipe:0",
                       "-c:a", "sbc", "-msbc", "1", "-f", "sbc", "pipe:1"]
    decode = common + ["-f", "sbc", "-i", "pipe:0", "-c:a", "pcm_s16le", "-f", "s16le", "pipe:1"]
    runner = executable(transport) if transport else None
    stats = {}
    previous = None
    for direction, seed, weight in (("tx", 23, 3), ("rx", 65001, 6)):
        source = stimulus(seed, weight)
        coded = pipe(encode, pcm(source), "encoder_failed")
        check_frames(coded)
        check(coded != previous, "identical_stimuli")
        previous = coded
        if runner:
            result = pipe([runner], coded, "transport_failed")
            returned(coded, result)
            coded = result
        raw = pipe(decode, coded, "decoder_failed")
        check(len(raw) == COUNT * 2, "decoded_extent")
        stats[direction] = compare(source, pcm(raw))
    return {"rate_hz": RATE, "channels": 1, "frames_each": FRAMES,
            "encoded_bytes_each": FRAMES*WIDTH, "decoded_bytes_each": COUNT*2,
            "external_transport": bool(runner), "software_loop": stats, "device_verified": False}


def self_test():
    def reject(fn, *args):
        try:
            fn(*args)
        except Mismatch:
            return
        raise Mismatch("negative_case")

    # Framing fixtures only. No codec is invoked and no synthetic byte
    # layout is presented as a successful encode or decode.
    f = bytearray(WIDTH)
    f[0] = 0xad
    f[3] = crc8(f[1:3] + f[4:8])
    data = bytes(f) * FRAMES
    returned(data, data)
    reject(check_frames, data[:-1])
    reject(check_frames, data + bytes(f))
    for offset in (0, 1, 3, 4, WIDTH-1, len(data)-WIDTH):
        bad = bytearray(data)
        bad[offset] ^= 1
        reject(check_frames, bad)
    bad = bytearray(data)
    bad[WIDTH+15] ^= 1
    reject(returned, data, bytes(bad))
    source = stimulus(23, 3)
    check(pcm(pcm(source)) == source, "pcm_conversion")
    delayed = [0]*73 + source[:-73]
    check(compare(source, delayed)["delay_samples"] == 73, "delay_measurement")
    reject(compare, source, delayed[:-1])
    reject(compare, source, [0]*SAMPLES + source[:-SAMPLES])
    reject(compare, source, stimulus(65001, 6))
    reject(compare, source, [0]*COUNT)
    reject(compare, source, [-v for v in delayed])
    return {"synthetic_checker": "passed", "codec_run": False}


class Parser(argparse.ArgumentParser):
    def error(self, message):
        raise Mismatch("arguments")


def main():
    parser = Parser(description=__doc__, allow_abbrev=False)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--self-test", action="store_true")
    mode.add_argument("--ffmpeg", type=Path)
    parser.add_argument("--transport", type=Path)
    args = parser.parse_args()
    check(not args.transport or args.ffmpeg, "transport_requires_ffmpeg")
    report = self_test() if args.self_test else probe(args.ffmpeg, args.transport)
    print(json.dumps(report, sort_keys=True))


if __name__ == "__main__":
    try:
        main()
    except Mismatch as error:
        sys.exit("mSBC check failed, " + str(error))
    except (OSError, subprocess.SubprocessError, ValueError, RuntimeError, OverflowError):
        sys.exit("mSBC check failed, missing executable or invalid pipeline")
