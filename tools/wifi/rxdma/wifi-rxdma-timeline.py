#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline RXDMA / Q6 ring timeline across Boot 62..74+ PianoWifi logs.

    python3 tools/wifi/rxdma/wifi-rxdma-timeline.py [--dump ../muyu-private-dump] [--min 62] [--check]

Extracts rxdma snap/cmp/hw/pf/src lines, q6 rxdma ptrs, 38-word q6 rx_ring[0/1/3].hw
and dst_ring[0].hw dumps, BHI transitions, VDEV +N ms timestamps, and Q6 assertions.
Outputs a per-boot summary, R2-vs-SRAM contradiction check, and rx0/rx1/rx3 field table.
`--check` exits non-zero if any log fails to parse. Makes no causal claims.
"""
import argparse
import re
import sys
from pathlib import Path


def boot_key(path: Path):
    m = re.match(r"boot(\d+)(.*)-wifi\.log", path.name)
    return int(m.group(1)), m.group(2)


def parse_hw_dump(lines, tag):
    """Parse 38-word hex dump lines for `crash: <tag> @addr [+off]: w0..w7`."""
    pat = re.compile(rf"crash: {re.escape(tag)} @([0-9a-f]+) \[\+([0-9a-f]+)\]: ([0-9a-f ]+)$")
    addr = None
    words = {}
    for line in lines:
        m = pat.search(line)
        if not m:
            continue
        addr = int(m.group(1), 16)
        base_off = int(m.group(2), 16)
        vals = [int(x, 16) for x in m.group(3).split()]
        for i, v in enumerate(vals):
            words[base_off + i * 4] = v
    return addr, words


def parse_log(path: Path):
    text = path.read_text(errors="replace").replace("\r", "")
    lines = text.splitlines()
    name = path.name[:-9]

    # Outcome & assertion
    l5_fail = "FAILED at stage 504" in text or "FAILED at stage 501" in text
    l6_assert = "FAILED at stage 613" in text
    l7_fail = "FAILED at stage 7" in text
    l7_vdev_bad = re.search(r"level 7: VDEV \+(\d+) ms before TX BHI 014fbff9", text)
    m_sfr = re.search(r'Q6-SFR\.bin"\): "([^"]+)"', text)
    sfr = m_sfr.group(1) if m_sfr else None
    m_line = re.search(r"line#(\d+)", sfr) if sfr else None
    assert_line = f"line#{m_line.group(1)}" if m_line else ("-" if not sfr else sfr)

    # First bad BHI
    snaps = re.findall(r"ring snap \d+: \+(\d+) ms .*?BHI dbg2/3 ([0-9a-f]+)/", text)
    bad_snap_ms = next((int(t) for t, v in snaps if v != "cafecace"), None)
    m_fail_bhi = re.search(r"level 6: fail state: .*?BHI err [0-9a-f]+ \(([0-9a-f]+) ([0-9a-f]+)", text)
    fail_bhi_bad = bool(m_fail_bhi and m_fail_bhi.group(2) != "cafecace")

    if l5_fail:
        outcome = "L5 fail"
        bad_when = "-"
    elif l6_assert:
        outcome = "L6 assert"
        bad_when = f"+{bad_snap_ms}ms" if bad_snap_ms is not None else "snap?"
    elif l7_vdev_bad:
        outcome = "L7 assert"
        bad_when = f"VDEV+{l7_vdev_bad.group(1)}ms"
    elif l7_fail:
        outcome = "L7 stop"
        bad_when = "-"
    elif fail_bhi_bad:
        outcome = "L6 stall"
        bad_when = "pre-reset"
    else:
        outcome = "unknown"
        bad_when = "-"

    # rxdma snap lines (before-scan / after-scan)
    rxdma_snaps = {}
    for m in re.finditer(
        r"level 6: rxdma snap (\S+): rx1=\(hp=([0-9a-f]+) tp=([0-9a-f]+) st=([0-9a-f]+) misc=([0-9a-f]+)\) "
        r"rx3=\(hp=([0-9a-f]+) tp=([0-9a-f]+)\) rx0=\(hp=([0-9a-f]+) tp=([0-9a-f]+)\) "
        r"dst0=\(hp=([0-9a-f]+) tp=([0-9a-f]+) st=([0-9a-f]+)\)",
        text,
    ):
        rxdma_snaps[m.group(1)] = {
            "rx1": (int(m.group(2), 16), int(m.group(3), 16)),
            "rx3": (int(m.group(6), 16), int(m.group(7), 16)),
            "rx0": (int(m.group(8), 16), int(m.group(9), 16)),
            "dst0": (int(m.group(10), 16), int(m.group(11), 16)),
        }

    # rxdma cmp lines
    rxdma_cmps = {}
    for m in re.finditer(
        r"level 6: rxdma cmp \(([^)]+)\): rx0\(st=([0-9a-f]+) misc=([0-9a-f]+) tp=([0-9a-f]+)/([0-9a-f]+) cint=([0-9a-f]+)/([0-9a-f]+) st=([0-9a-f]+)\) "
        r"rx3\(st=([0-9a-f]+) misc=([0-9a-f]+) tp=([0-9a-f]+)/([0-9a-f]+) cint=([0-9a-f]+)/([0-9a-f]+) st=([0-9a-f]+)\)",
        text,
    ):
        rxdma_cmps[m.group(1)] = {
            "rx0_misc": int(m.group(3), 16), "rx0_tp_ptr": int(m.group(5), 16), "rx0_cint": int(m.group(6), 16),
            "rx3_misc": int(m.group(10), 16), "rx3_tp_ptr": int(m.group(12), 16), "rx3_cint": int(m.group(13), 16),
        }

    # Crash/final BAR0 rxdma hw & pf & src r2
    def parse_bar0_hw(rx_name):
        m = re.search(rf"level 6: rxdma {rx_name} hw: r2 hp=([0-9a-f]+) tp=([0-9a-f]+)", text)
        return (int(m.group(1), 16), int(m.group(2), 16)) if m else None

    bar0_rx0 = parse_bar0_hw("rx0")
    bar0_rx1 = parse_bar0_hw("rx1")
    bar0_rx3 = parse_bar0_hw("rx3")
    bar0_dst0 = parse_bar0_hw("dst0")
    bar0_rx4 = parse_bar0_hw("rx4")

    pfs = {}
    for m in re.finditer(
        r"level 6: rxdma (rx[013]) pf: cint_st=([0-9a-f]+) empty=([0-9a-f]+) pf_tmr=([0-9a-f]+) pf_st=([0-9a-f]+) tmr_thr=([0-9a-f]+)",
        text,
    ):
        pfs[m.group(1)] = {
            "cint_st": int(m.group(2), 16),
            "empty": int(m.group(3), 16),
            "pf_tmr": int(m.group(4), 16),
        }

    m_src_r2 = re.search(
        r"level 6: rxdma src r2: .*?rx1=\(([0-9a-f]+) ([0-9a-f]+)\).*?"
        r"(?:rx0=\(([0-9a-f]+) ([0-9a-f]+)\) rx3=\(([0-9a-f]+) ([0-9a-f]+)\))?",
        text,
    )

    # Q6 SRAM pointers
    m_ptrs = re.search(
        r"crash: q6 rxdma ptrs: rx1_tp\[@([0-9a-f]+)\]=([0-9a-f]+) dst0_hp\[@([0-9a-f]+)\]=([0-9a-f]+)"
        r"(?: rx0_tp\[@([0-9a-f]+)\]=([0-9a-f]+) rx3_tp\[@([0-9a-f]+)\]=([0-9a-f]+))?",
        text,
    )
    q6_ptrs = {}
    if m_ptrs:
        q6_ptrs["rx1_tp"] = int(m_ptrs.group(2), 16)
        q6_ptrs["dst0_hp"] = int(m_ptrs.group(4), 16)
        if m_ptrs.group(6) is not None:
            q6_ptrs["rx0_tp"] = int(m_ptrs.group(6), 16)
            q6_ptrs["rx3_tp"] = int(m_ptrs.group(8), 16)

    hw0_addr, hw0 = parse_hw_dump(lines, "q6 rx_ring[0].hw")
    hw1_addr, hw1 = parse_hw_dump(lines, "q6 rx_ring[1].hw")
    hw3_addr, hw3 = parse_hw_dump(lines, "q6 rx_ring[3].hw")
    dst0_addr, dst0_hw = parse_hw_dump(lines, "q6 dst_ring[0].hw")

    # Q6 rx_ctxt [+ae0] state words (+0xaf4, +0xaf8, +0xafc) per MAC
    rx_ctxts = []
    for m in re.finditer(
        r"crash:\s+q6 rx_ctxt @([0-9a-fA-F]{8}) \[\+ae0\]:\s+"
        r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+"
        r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})",
        text,
    ):
        rx_ctxts.append(
            (
                int(m.group(1), 16),
                int(m.group(7), 16),  # +0xaf4
                int(m.group(8), 16),  # +0xaf8
                int(m.group(9), 16),  # +0xafc
            )
        )

    # Sanity check: expected line counts if tags exist
    has_rxdma_hw_line = any("level 6: rxdma rx1 hw:" in l for l in lines)
    has_q6_ptrs_line = any("crash: q6 rxdma ptrs:" in l for l in lines)
    has_hw1_line = any("crash: q6 rx_ring[1].hw" in l for l in lines)
    parse_error = (
        outcome == "unknown"
        or (has_rxdma_hw_line and bar0_rx1 is None)
        or (has_q6_ptrs_line and not q6_ptrs)
        or (has_hw1_line and len(hw1) < 38)
    )

    return {
        "name": name,
        "outcome": outcome,
        "bad_when": bad_when,
        "assert": assert_line,
        "snaps": rxdma_snaps,
        "cmps": rxdma_cmps,
        "bar0_rx0": bar0_rx0,
        "bar0_rx1": bar0_rx1,
        "bar0_rx3": bar0_rx3,
        "bar0_dst0": bar0_dst0,
        "bar0_rx4": bar0_rx4,
        "pfs": pfs,
        "src_r2": bool(m_src_r2),
        "q6_ptrs": q6_ptrs,
        "hw0": (hw0_addr, hw0),
        "hw1": (hw1_addr, hw1),
        "hw3": (hw3_addr, hw3),
        "dst0_hw": (dst0_addr, dst0_hw),
        "rx_ctxts": rx_ctxts,
        "parse_error": parse_error,
    }


def fmt_pair(p):
    if p is None:
        return "-"
    return f"{p[0]:x}/{p[1]:x}"


def fmt_hex(v):
    return f"{v:x}" if v is not None else "-"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dump", default=str(Path(__file__).resolve().parents[4] / "muyu-private-dump"))
    ap.add_argument("--min", type=int, default=62)
    ap.add_argument("--check", action="store_true")
    args = ap.parse_args()

    logs = sorted(Path(args.dump).glob("boot*-wifi.log"), key=boot_key)
    rows = [parse_log(p) for p in logs if boot_key(p)[0] >= args.min]
    if not rows:
        print("no logs found", file=sys.stderr)
        return 2

    print("=== Boot 62-74+ RXDMA Summary ===")
    print(f"{'log':16} {'outcome':9} {'bad_at':10} {'assert':9} {'dst0(hp/tp)':11} {'frames':6} "
          f"{'rx0_R2':9} {'rx0_tp':6} {'rx1_R2':9} {'rx1_tp':6} {'rx3_R2':9} {'rx3_tp':6} {'mismatch'}")

    contradictions = []
    for r in rows:
        dst0 = r["bar0_dst0"] or (r["snaps"].get("after-scan", {}).get("dst0"))
        if not dst0 and r["dst0_hw"][1]:
            dst0 = (r["dst0_hw"][1].get(0x70, 0) & 0xffff, r["dst0_hw"][1].get(0x6c, 0) >> 16)
        frames = dst0[0] // 8 if dst0 else (r["q6_ptrs"]["dst0_hp"] // 8 if "dst0_hp" in r["q6_ptrs"] else None)

        rx0_r2 = r["bar0_rx0"] or r["snaps"].get("after-scan", {}).get("rx0")
        rx1_r2 = r["bar0_rx1"] or r["snaps"].get("after-scan", {}).get("rx1")
        rx3_r2 = r["bar0_rx3"] or r["snaps"].get("after-scan", {}).get("rx3")

        rx0_tp = r["q6_ptrs"].get("rx0_tp")
        if rx0_tp is None and r["hw0"][1]:
            rx0_tp = r["hw0"][1].get(0x40)
        rx1_tp = r["q6_ptrs"].get("rx1_tp")
        if rx1_tp is None and r["hw1"][1]:
            rx1_tp = r["hw1"][1].get(0x40)
        rx3_tp = r["q6_ptrs"].get("rx3_tp")
        if rx3_tp is None and r["hw3"][1]:
            rx3_tp = r["hw3"][1].get(0x40)

        mis = []
        if rx0_r2 is not None and rx0_tp is not None and rx0_r2[1] != rx0_tp:
            mis.append(f"rx0(R2_tp={rx0_r2[1]:x}!=sram={rx0_tp:x})")
            contradictions.append((r["name"], "rx0", rx0_r2[0], rx0_r2[1], rx0_tp))
        if rx1_r2 is not None and rx1_tp is not None and rx1_r2[1] != rx1_tp:
            mis.append(f"rx1(R2_tp={rx1_r2[1]:x}!=sram={rx1_tp:x})")
            contradictions.append((r["name"], "rx1", rx1_r2[0], rx1_r2[1], rx1_tp))
        if rx3_r2 is not None and rx3_tp is not None and rx3_r2[1] != rx3_tp:
            mis.append(f"rx3(R2_tp={rx3_r2[1]:x}!=sram={rx3_tp:x})")
            contradictions.append((r["name"], "rx3", rx3_r2[0], rx3_r2[1], rx3_tp))

        print(f"{r['name']:16} {r['outcome']:9} {r['bad_when']:10} {r['assert']:9} "
              f"{fmt_pair(dst0):11} {str(frames) if frames is not None else '-':>6} "
              f"{fmt_pair(rx0_r2):9} {fmt_hex(rx0_tp):>6} "
              f"{fmt_pair(rx1_r2):9} {fmt_hex(rx1_tp):>6} "
              f"{fmt_pair(rx3_r2):9} {fmt_hex(rx3_tp):>6} "
              f"{','.join(mis) if mis else '-'}")

    print("\n=== Q6 rx_ring[0/1/3].hw Field Comparison (38-word dumps) ===")
    print(f"{'log':16} {'ring':4} {'addr':8} {'+34':4} {'+38':4} {'+3c':8} {'+40':4} {'+70':8} {'+74':8} {'+90':4} {'+94':4} {'tp_addr':8}")
    for r in rows:
        for ring_name, key_hw in (("rx0", "hw0"), ("rx1", "hw1"), ("rx3", "hw3")):
            addr, w = r[key_hw]
            if not w:
                continue
            print(f"{r['name']:16} {ring_name:4} {addr:08x} "
                  f"{w.get(0x34, 0):4x} {w.get(0x38, 0):4x} {w.get(0x3c, 0):08x} "
                  f"{w.get(0x40, 0):4x} {w.get(0x70, 0):08x} {w.get(0x74, 0):08x} "
                  f"{w.get(0x90, 0):4x} {w.get(0x94, 0):4x} {w.get(0x20, 0):08x}")

    print("\n=== Q6 rx_ctxt State Bits (+0xaf4/+0xaf8/+0xafc) Across Boot 62-75 ===")
    print(f"{'log':16} {'outcome':9} {'assert':9} {'m0_af4':6} {'m0_af8':6} {'m0_afc':6} {'m1_af4':6} {'m1_af8':6} {'m1_afc':6}")
    for r in rows:
        cs = r["rx_ctxts"]
        if not cs:
            continue
        m0 = cs[0] if len(cs) >= 1 else None
        m1 = cs[1] if len(cs) >= 2 else None
        print(
            f"{r['name']:16} {r['outcome']:9} {r['assert']:9} "
            f"{fmt_hex(m0[1] if m0 else None):>6} {fmt_hex(m0[2] if m0 else None):>6} {fmt_hex(m0[3] if m0 else None):>6} "
            f"{fmt_hex(m1[1] if m1 else None):>6} {fmt_hex(m1[2] if m1 else None):>6} {fmt_hex(m1[3] if m1 else None):>6}"
        )

    print("\n=== R2 vs Q6 SRAM Tail Contradictions ===")
    if contradictions:
        for cname, ring, r2_hp, r2_tp, sram_tp in contradictions:
            print(f"  {cname} {ring}: BAR0 R2 hp={r2_hp:#x} tp={r2_tp:#x} vs Q6 SRAM tp_addr={sram_tp:#x}")
    else:
        print("  none")

    bad = [r["name"] for r in rows if r["parse_error"]]
    print("unparsed logs:", bad or "none")
    if args.check and bad:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
