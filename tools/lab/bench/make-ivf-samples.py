#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate exact sparse 420v references for the two Muyu 4K motion fixtures."""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess


WIDTH, HEIGHT, FRAMES, FPS, COLS, ROWS = 3840, 2160, 120, 30, 20, 12
SOURCES = {
    'vp9': (b'VP90', 'ab2b216b120e3d54b7ebff05f5848d106e65df7014fa3f14a389e0a6b8654fb0'),
    'av1': (b'AV01', 'ab415145c372de58572f2c8521ea7e98380bcd2906e93b32c39f19382d5af49c'),
}
REFERENCES = {
    'vp9': 'b0c9e8dab985fde251250755f6fd9c72eab2b0081a41fd5c0477d6da8c8e1a86',
    'av1': '3df75334fd0e40dd44f235be19d6a052d93693dc47535b485671c986b636b2f1',
}


def check_source(path, codec):
    tag, expected = SOURCES[codec]
    digest = hashlib.sha256()
    with path.open('rb') as src:
        for chunk in iter(lambda: src.read(131072), b''):
            digest.update(chunk)
    if digest.hexdigest() != expected:
        raise ValueError('unexpected motion fixture for the selected codec')
    return struct.pack('<8s4s6H32s', b'MUYUIVF1', tag, WIDTH, HEIGHT, FRAMES, FPS,
                       COLS, ROWS, digest.digest())


def offsets():
    # Pick one complete 2x2 block at the centre of each grid cell. FFmpeg
    # exposes planar Y/U/V. The probe reads the corresponding interleaved UV.
    plane = WIDTH * HEIGHT
    for row in range(ROWS):
        y = (2*row + 1)*HEIGHT // (4*ROWS)
        for col in range(COLS):
            x = (2*col + 1)*WIDTH // (4*COLS)
            p = 2*y*WIDTH + 2*x
            u = plane + y*(WIDTH//2) + x
            yield from (p, p+1, p+WIDTH, p+WIDTH+1, u, u+plane//4)


def decode(path, decoder):
    cmd = ['ffmpeg', '-nostdin', '-v', 'error', '-xerror', '-protocol_whitelist', 'file,pipe',
           '-hwaccel', 'none', '-threads', '2', '-c:v', decoder, '-f', 'ivf', '-i', str(path.resolve()),
           '-map', '0:v:0', '-an', '-sn', '-dn', '-fps_mode', 'passthrough',
           '-pix_fmt', 'yuv420p', '-threads', '1', '-f', 'rawvideo', 'pipe:1']
    sites = tuple(offsets())
    raw = bytearray(WIDTH * HEIGHT * 3 // 2)
    frames = []
    with subprocess.Popen(cmd, stdout=subprocess.PIPE) as proc:
        try:
            for _ in range(FRAMES):
                if proc.stdout.readinto(raw) != len(raw):
                    raise ValueError('truncated software decode')
                frames.append(bytes(raw[i] for i in sites))
            if proc.stdout.read(1) or proc.wait():
                raise ValueError('extra frame or decoder failure')
        finally:
            if proc.poll() is None:
                proc.kill()
    return frames


def separation(frames):
    def distance(x, y):
        return sum(a != b for a, b in zip(x, y))

    planes = {
        'y': [b''.join(f[i:i+4] for i in range(0, len(f), 6)) for f in frames],
        'cb': [f[4::6] for f in frames],
        'cr': [f[5::6] for f in frames],
    }
    minimum = {name: min(distance(a, b) for i, a in enumerate(values) for b in values[:i])
               for name, values in planes.items()}
    minimum['swapped_pairs'] = min(distance(u, v) for u, v in zip(planes['cb'], planes['cr']))
    if not all(minimum.values()):
        raise ValueError('sampling cannot distinguish every frame and chroma order')
    return minimum


def generate(path, codec, output):
    header = check_source(path, codec)
    frames = decode(path, 'vp9' if codec == 'vp9' else 'libdav1d')
    minimum = separation(frames)
    reference = header + b''.join(frames)
    digest = hashlib.sha256(reference).hexdigest()
    if digest != REFERENCES[codec]:
        raise ValueError('software sample values differ from the pinned motion reference')
    # Refuse to replace any existing file, including the input.
    with output.open('xb') as dest:
        dest.write(reference)
    return dict(codec=codec, frames=FRAMES, luma_per_frame=4*ROWS*COLS, chroma_pairs_per_frame=ROWS*COLS,
                min_distinct_samples=minimum, bytes=len(reference), source_sha256=SOURCES[codec][1],
                reference_sha256=digest)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--codec', required=True, choices=SOURCES)
    parser.add_argument('source', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(generate(args.source, args.codec, args.output), indent=2))
    except (ValueError, OSError) as exc:
        parser.error(str(exc))
