#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Read only typed BT metadata from saved text diagnostics. No live inputs.

Never print a log line, file name, controller identity, HCI handle, voice
sample or timestamp. Counters from separate boots must not be added.
"""
import argparse
from collections import Counter
import io
import json
import os
from pathlib import Path
import re
import stat
import sys

LIMIT = 32 << 20
MAX_LINE = 8192
SIZE = re.compile(rb"bt-sco: Read_Buffer_Size aclLen=(\d{1,5}) scoLen=(\d{1,3}) "
                  rb"aclPkts=(\d{1,5}) scoPkts=(\d{1,5})\b")
MEDIA = re.compile(rb"bt-sco: (RX|TX)#\d{1,6} hdr=[\da-fA-F]{1,8} len=(\d{1,3}) data=")
# Only the three public header positions. No payload extraction or playback.
MARKER = re.compile(rb"01[ -]?(?:08|38|c8|f8)[ -]?ad", re.I)
COUNTS = re.compile(rb"\bsco=(\d{1,18})/(\d{1,18})\b", re.I)
LINK = re.compile(rb"bt-sco: sync conn complete status=([\da-fA-F]{2}) handle=[\da-fA-F]{1,4} "
                  rb"type=(\d) rxLen=(\d{1,5}) txLen=(\d{1,5}) air=([\da-fA-F]{2})\b")
ENH = re.compile(rb"bt-sco: tx op=(043[dDeE]) tx=([\da-fA-F]{2}) rx=([\da-fA-F]{2}) "
                 rb"in=([\da-fA-F]{2})/([\da-fA-F]{2})/[\da-fA-F]{2} "
                 rb"out=([\da-fA-F]{2})/([\da-fA-F]{2})/[\da-fA-F]{2} "
                 rb"lat=(\d{1,5}) pkt=([\da-fA-F]{4})\b")
ORIG = re.compile(rb"bt-sco: from legacy voice=0063 txBw=8000 rxBw=8000\b")
LEGACY = re.compile(rb"bt-sco: tx op=042[89] len=\d{1,3}\b")
ERROR = re.compile(rb"bt-path1: H4 TX failed \(-15\); type=03 len=\d{1,4}\b")


def require(ok):
    if not ok:
        raise ValueError


def scan(stream):
    widths = {"TX": Counter(), "RX": Counter()}
    markers = {"TX": 0, "RX": 0}
    counts = Counter()
    sizes, links, config = set(), set(), set()
    high = [0, 0]
    any_record = False
    consumed = 0
    while True:
        line = stream.readline(MAX_LINE + 1)
        if not line:
            break
        consumed += len(line)
        require(consumed <= LIMIT and len(line) <= MAX_LINE and b"\0" not in line)
        if b"bt-sco: " in line:
            media = MEDIA.search(line)
            if media:
                direction = media[1].decode("ascii")
                length = int(media[2])
                require(length <= 255)
                widths[direction][length] += 1
                markers[direction] += int(length >= 3 and MARKER.match(line, media.end()) is not None)
                any_record = True
                continue
            size = SIZE.search(line)
            link = LINK.search(line)
            setup = ENH.search(line)
            if size:
                item = tuple(map(int, size.groups()))
                require(item[1] <= 255 and max(item) <= 65535)
                sizes.add(item)
                counts["buffer_reports"] += 1
            elif link:
                if int(link[1],16):
                    counts["failed_links"] += 1
                else:
                    fields = int(link[2]), int(link[3]), int(link[4]), int(link[5],16)
                    require(fields[0] in (0,2) and max(fields[1:3]) <= 65535 and fields[3] <= 3)
                    links.add(fields)
                    counts["successful_links"] += 1
            elif setup:
                fields = tuple(int(setup[i], 10 if i == 8 else 16) for i in range(1,10))
                require(fields[7] <= 65535)
                config.add(fields)
                counts["enhanced"] += 1
            elif ORIG.search(line):
                counts["legacy_0063_duplex_8000"] += 1
            elif LEGACY.search(line):
                counts["legacy"] += 1
            else:
                continue
            require(len(sizes) + len(links) + len(config) <= 128)
            any_record = True
        elif b"bt-path1: " in line:
            # Preserve per-file high water marks. A reset or a new log
            # cannot be used to infer dropped packets or call duration.
            data = COUNTS.search(line, line.index(b"bt-path1: "))
            if data:
                pair = int(data[1]),int(data[2])
                high = [max(a,b) for a,b in zip(high,pair)]
                counts["counter_reports"] += 1
                if min(pair) > 0:
                    counts["duplex_snapshots"] += 1
                any_record = True
            if ERROR.search(line):
                counts["sco_tx_error_minus15"] += 1
                any_record = True
    require(any_record)
    return dict(counts=dict(counts), buffers=sorted(sizes), links=sorted(links),
                setup=sorted(config), maximum_tx_rx=high, packet_widths=widths,
                msbc_header_matches=markers, codec_verified=False, call_verified=False)


def inspect(path):
    initial = path.lstat()
    require(stat.S_ISREG(initial.st_mode) and 0 < initial.st_size <= LIMIT)
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        before = os.fstat(fd)
        require(os.path.samestat(initial,before) and stat.S_ISREG(before.st_mode))
        result = scan(stream)
        after = os.fstat(fd)
        require(os.path.samestat(initial,path.lstat()) and
                initial.st_size == before.st_size == after.st_size and
                initial.st_mtime_ns == before.st_mtime_ns == after.st_mtime_ns)
    return result


def self_test():
    sample = (b"unrelated SCO=700/700\n"
              b"bt-sco: Read_Buffer_Size aclLen=1024 scoLen=240 aclPkts=7 scoPkts=4\n"
              b"bt-sco: tx op=043d tx=03 rx=03 in=03/00/00 out=03/00/00 lat=12 pkt=0380\n"
              b"bt-sco: from legacy voice=0063 txBw=8000 rxBw=8000\n"
              b"bt-sco: sync conn complete status=00 handle=efd type=2 rxLen=60 txLen=60 air=03\n"
              b"bt-sco: RX#2 hdr=0efd len=60 data=01 38 ad private\n"
              b"bt-sco: TX#5 hdr=0efd len=120 data=00 08 ad private\n"
              b"bt-path1: H4 TX failed (-15); type=03 len=124 raw=145 sco=5/0\n"
              b"bt-path1: SCO=4/8(drop=0)\n")
    r = scan(io.BytesIO(sample))
    require(r["buffers"] == [(1024,240,7,4)] and r["links"] == [(2,60,60,3)])
    require(r["maximum_tx_rx"] == [5,8] and r["counts"]["duplex_snapshots"] == 1)
    require(r["setup"] == [(0x43d,3,3,3,0,3,0,12,0x380)])
    require(r["msbc_header_matches"] == {"RX":1,"TX":0} and not r["codec_verified"])
    require("private" not in json.dumps(r) and scan(io.BytesIO(sample.replace(b"efd",b"063"))) == r)
    for bad in (b"", b"other SCO=1/9", b"\0" + sample, sample + b"x"*(MAX_LINE+1),
                sample.replace(b"len=60 data=",b"len=999 data=")):
        try:
            scan(io.BytesIO(bad))
        except ValueError:
            continue
        raise ValueError
    return "passed"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--log", type=Path, action="append", default=[])
    args = parser.parse_args()
    if not args.log and not args.self_test:
        parser.error("supply --self-test or an explicit --log")
    out = {}
    try:
        if args.self_test:
            out["synthetic"] = self_test()
        if args.log:
            require(len(args.log) <= 32)
            out["reports"] = [inspect(f) for f in args.log]
    except (OSError, ValueError):
        print('{"error":"history_rejected"}', file=sys.stderr)
        return 1
    print(json.dumps(out,sort_keys=True))
    return 0


if __name__ == "__main__":
    sys.exit(main())
