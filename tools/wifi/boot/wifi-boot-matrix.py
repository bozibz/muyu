#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-boot matrix of the PianoWifi device logs (offline, reads private logs only).

Every `bootNN*-wifi.log` in the private dump is reduced to the facts that decide whether two
runs can be compared: the hardware cookie conversion (HWCC) state, the announced HTT rings,
the refill ring, the Level 6 scan outcome and where the Q6 assertion showed up.  A run only
excludes a variable if every other column matches the run it is compared with.

    python3 tools/wifi/boot/wifi-boot-matrix.py [--dump ../muyu-private-dump] [--min 44] [--check]

`--check` exits non-zero only when a log cannot be parsed (no HWCC state). It makes no claim about causes.
"""
import argparse
import re
import sys
from pathlib import Path

FINDING = (
    "Boot 49..57 (hwcc=1, refill ring not drained) and Boot 61 (current kernel collection, hwcc=1, Boot 57 arguments) "
    "finished the Level 6 scan. The scan asserted in Boot 58A..59B (hwcc=0) and in Boot 60 (hwcc=1 with RBM 6 and "
    "wmiinit-ext=14). The Level 7 assertion after VDEV_START is independent of these."
)

# The grouping below is by log name only (Boot 58A and later used the newer kernel collections); it is a label for
# the reader, not a proof that the kernel collection is the cause.
def key(path: Path):
    m = re.match(r"boot(\d+)(.*)-wifi\.log", path.name)
    return int(m.group(1)), m.group(2)


def parse(path: Path):
    text = path.read_text(errors="replace").replace("\r", "")
    row = {"name": path.name[:-9]}
    m = re.search(r"DP phase 2 before WMI_INIT: .*?hwcc (\d)", text)
    if not m:
        m = re.search(r"DP phase 1 planned .*?hwcc (\d)", text)
    row["hwcc"] = int(m.group(1)) if m else None
    m = re.search(r"rings announced (\d+) of (\d+); refill: (\d+) buffer\(s\) given, "
                  r"the firmware's tail at (\d+)", text)
    row["rings"] = f"{m.group(1)}/{m.group(2)}" if m else "-"
    row["given"] = int(m.group(3)) if m else None
    row["tail"] = int(m.group(4)) if m else None
    m = re.search(r"the scan: (\d+) channel\(s\) asked for.*?(completed|did not report an end)", text)
    row["asked"] = int(m.group(1)) if m else None
    row["scan_done"] = bool(m and m.group(2) == "completed")
    row["w43"] = (re.search(r"WMI_INIT resource W43 (0x[0-9a-f]+)", text) or [None, "-"])[1]
    row["rbm6"] = "software ring 1" in text
    row["rxsel"] = bool(re.search(r"HTT RX selection mode [1-9]", text))
    row["l5_fail"] = "FAILED at stage 504" in text or "FAILED at stage 501" in text
    row["l6_assert"] = "FAILED at stage 613" in text
    row["l7_assert"] = bool(re.search(r"level 7: VDEV \+\d+ ms before TX BHI 014fbff9", text)) or \
        "level 7 pre-TX assertion" in text
    row["drained"] = bool(row["given"] and row["tail"] is not None and row["tail"] >= row["given"] - 1)
    snaps = re.findall(r"ring snap \d+: \+(\d+) ms .*?BHI dbg2/3 (\w+)/", text)
    row["first_bad_ms"] = next((int(t) for t, v in snaps if v != "cafecace"), None)
    row["ev"] = re.findall(r"scan event \d+: \+(\d+) ms type 0x8 reason \d+ freq (\d+)", text)
    return row


def outcome(r):
    if r["l5_fail"]:
        return "L5 fail"
    if r["l6_assert"]:
        return "L6 assert"
    if r["l7_assert"]:
        return "L7 assert"
    if r["scan_done"]:
        return "scan ok"
    return "scan open"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", default=str(Path(__file__).resolve().parents[4] / "muyu-private-dump"))
    ap.add_argument("--min", type=int, default=44)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()
    logs = sorted(Path(args.dump).glob("boot*-wifi.log"), key=key)
    rows = [parse(p) for p in logs if key(p)[0] >= args.min]
    if not rows:
        print("no logs found in", args.dump, file=sys.stderr)
        return 2
    print(f"{'log':16} {'hwcc':>4} {'rings':>5} {'given':>6} {'tail':>5} {'RBM6':>4} {'0x0c':>4} "
          f"{'W43':>11} {'outcome':>10} {'bad BHI':>8}")
    for r in rows:
        print(f"{r['name']:16} {str(r['hwcc']):>4} {r['rings']:>5} {str(r['given']):>6} {str(r['tail']):>5} "
              f"{'y' if r['rbm6'] else '-':>4} {'y' if r['rxsel'] else '-':>4} {r['w43']:>11} "
              f"{outcome(r):>10} {str(r['first_bad_ms'] or '-'):>8}")
    ok = [r for r in rows if r["hwcc"] is not None and not r["drained"] and r["asked"] is not None
          and key(Path(r["name"] + "-wifi.log")) >= key(Path("boot49-wifi.log"))]
    print()
    for label, pick in (("older KC (before Boot 58A)", lambda r: key(Path(r["name"] + "-wifi.log")) < key(Path("boot58a-wifi.log"))),
                        ("newer KC (Boot 58A on)", lambda r: key(Path(r["name"] + "-wifi.log")) >= key(Path("boot58a-wifi.log")))):
        for h in (1, 0):
            group = [r for r in ok if pick(r) and r["hwcc"] == h]
            print(f"{label}, hwcc={h}: {len(group)} runs, {sum(1 for r in group if r['l6_assert'])} Level 6 assertions")
    print(FINDING)
    # --check only verifies that every log was understood; it makes no claim about causes.
    bad = [r["name"] for r in rows if (r["hwcc"] is None and not r["l5_fail"]) or outcome(r) not in ("L5 fail", "L6 assert", "L7 assert", "scan ok", "scan open")]
    print("unparsed logs:", bad or "none")
    if args.check and bad:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
