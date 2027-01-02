#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline RXDMA hardware register snapshot, ring-map, pool-ownership, and TP-writeback analyzer.

Usage:
    python3 tools/wifi/rxdma/wifi-rxdma-hwcfg.py --selftest
    python3 tools/wifi/rxdma/wifi-rxdma-hwcfg.py --cache <scratch> --logs ../muyu-private-dump [--out <file>] [--check]

Pure offline analysis (zero device access). Refuses to write output inside the git repository.
"""

from __future__ import annotations

import argparse
import glob
import pathlib
import re
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parents[3]
DEFAULT_LOGS = ROOT.parent / "muyu-private-dump"
DEFAULT_FW = DEFAULT_LOGS / "os4040/firmware/kiwi/amss20.bin"

HRAM_BASE = 0x0147F000
RXHW_BASE = 0x015189E0

RING_POOLS = [
    ("rx0.m0", 0x01482910, 8, 0x400),
    ("rx1.m0", 0x01484AA8, 12, 0x3C0),
    ("rx3.m0", 0x01484BB0, 12, 0x80),
    ("rx1.m1", 0x01484CC0, 12, 0x3C0),
    ("rx3.m1", 0x01484DC8, 12, 0x80),
]

RXHW_ENTRIES = [
    ("rx0.m0", 0x015189F8),
    ("rx0.m1", 0x01518A90),
    ("rx1.m0", 0x01518B28),
    ("rx1.m1", 0x01518BC0),
    ("rx2.m0", 0x01518C58),
    ("rx2.m1", 0x01518CF0),
    ("rx3.m0", 0x01518D88),
    ("rx3.m1", 0x01518E20),
    ("rx4.m0", 0x01518EB8),
    ("rx4.m1", 0x01518F50),
    ("dst0.m0", 0x01519250),
    ("dst0.m1", 0x015192E8),
]


def require(cond: bool, msg: str) -> None:
    if not cond:
        raise AssertionError(msg)


def check_out_outside_repo(out_path: pathlib.Path, repo_root: pathlib.Path = ROOT) -> None:
    resolved_out = out_path.resolve()
    resolved_root = repo_root.resolve()
    try:
        resolved_out.relative_to(resolved_root)
    except ValueError:
        return
    raise SystemExit(f"REFUSED: --out {resolved_out} must be outside repo {resolved_root}")


def sim_18d6cc8(mask: int, nbits: int, val: int) -> int:
    """Exact simulation of Q6 RAM helper 0x018d6cc8(r0=mask, r1=nbits, r2=val)."""
    r0 = mask & 0xFFFFFFFF
    r3 = 0
    r4 = 0
    while True:
        r5 = (val << r4) & 0xFFFFFFFF
        r6 = (0x7 << r4) & 0xFFFFFFFF
        r5 |= r3 & (~r6 & 0xFFFFFFFF)
        if r0 & 1:
            r3 = r5
        r0 >>= 1
        r4 += 3
        if not (nbits > r4):
            break
    return r3 & 0xFFFFFFFF


def parse_hex_u32(tok: str) -> int:
    return int(tok, 16) & 0xFFFFFFFF


def parse_rxdma_log_lines(lines: list[str]) -> dict:
    """Parse level 6: rxdma ... and crash: q6 rxdma ptrs lines from a *-wifi.log."""
    info: dict = {
        "ctl": None,
        "rings": {},
        "snaps": {},
        "pf": {},
        "q6_ptrs": None,
        "legacy_boot66": False,
    }
    for ln in lines:
        m = re.search(
            r"rxdma ctl:\s*4000=([0-9a-f]+)\s+401c=([0-9a-f]+)\s+4058=([0-9a-f]+)\s+"
            r"5500=([0-9a-f]+)\s+5534=([0-9a-f]+)\s+5538=([0-9a-f]+)\s+"
            r"553c=([0-9a-f]+)\s+5540=([0-9a-f]+)",
            ln,
            re.I,
        )
        if m:
            keys = ("4000", "401c", "4058", "5500", "5534", "5538", "553c", "5540")
            info["ctl"] = {k: int(v, 16) for k, v in zip(keys, m.groups())}
            continue

        m = re.search(
            r"rxdma (rx[013]) hw:\s*r2 hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\s+"
            r"r0 base=([0-9a-f]+)/([0-9a-f]+)\s+id=([0-9a-f]+)\s+"
            r"st=([0-9a-f]+)\s+misc=([0-9a-f]+)\s+tp_addr=([0-9a-f]+)/([0-9a-f]+)\s+"
            r"cint=([0-9a-f]+)/([0-9a-f]+)",
            ln,
            re.I,
        )
        if m:
            rname = m.group(1)
            info["rings"][rname] = {
                "hp": int(m.group(2), 16),
                "tp": int(m.group(3), 16),
                "base_lo": int(m.group(4), 16),
                "base_hi": int(m.group(5), 16),
                "id": int(m.group(6), 16),
                "st": int(m.group(7), 16),
                "misc": int(m.group(8), 16),
                "tp_lo": int(m.group(9), 16),
                "tp_hi": int(m.group(10), 16),
                "cint0": int(m.group(11), 16),
                "cint1": int(m.group(12), 16),
            }
            continue

        # Boot 66 legacy format without st=
        m = re.search(
            r"rxdma (rx1) hw:\s*r2 hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\s+"
            r"r0 base=([0-9a-f]+)/([0-9a-f]+)\s+id=([0-9a-f]+)\s+"
            r"misc=([0-9a-f]+)\s+tp_addr=([0-9a-f]+)/([0-9a-f]+)",
            ln,
            re.I,
        )
        if m:
            info["legacy_boot66"] = True
            info["rings"]["rx1"] = {
                "hp": int(m.group(2), 16),
                "tp": int(m.group(3), 16),
                "base_lo": int(m.group(4), 16),
                "base_hi": int(m.group(5), 16),
                "id": int(m.group(6), 16),
                "st": int(m.group(7), 16),  # Boot 66 labeled R0+0x0c as misc=
                "misc": None,
                "tp_lo": int(m.group(9), 16),
                "tp_hi": None,
                "cint0": None,
                "cint1": None,
            }
            continue

        m = re.search(
            r"rxdma (rx4) hw:\s*r2 hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\s+"
            r"r0 base=([0-9a-f]+)/([0-9a-f]+)\s+st=([0-9a-f]+)\s+misc=([0-9a-f]+)",
            ln,
            re.I,
        )
        if m:
            info["rings"]["rx4"] = {
                "hp": int(m.group(2), 16),
                "tp": int(m.group(3), 16),
                "base_lo": int(m.group(4), 16),
                "base_hi": int(m.group(5), 16),
                "st": int(m.group(6), 16),
                "misc": int(m.group(7), 16),
            }
            continue

        m = re.search(
            r"rxdma (dst0) hw:\s*r2 hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\s+"
            r"r0 base=([0-9a-f]+)/([0-9a-f]+)\s+id=([0-9a-f]+)\s+"
            r"(?:st=([0-9a-f]+)\s+)?misc=([0-9a-f]+)\s+hp_addr=([0-9a-f]+)/([0-9a-f]+)",
            ln,
            re.I,
        )
        if m:
            info["rings"]["dst0"] = {
                "hp": int(m.group(2), 16),
                "tp": int(m.group(3), 16),
                "base_lo": int(m.group(4), 16),
                "base_hi": int(m.group(5), 16),
                "id": int(m.group(6), 16),
                "st": int(m.group(7), 16) if m.group(7) else int(m.group(8), 16),
                "misc": int(m.group(8), 16) if m.group(7) else None,
                "hp_lo": int(m.group(9), 16),
                "hp_hi": int(m.group(10), 16),
            }
            continue

        m = re.search(
            r"rxdma snap (before-scan|after-scan):\s*"
            r"rx1=\(hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\s+st=([0-9a-f]+)\s+misc=([0-9a-f]+)\)\s*"
            r"rx3=\(hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\)\s*"
            r"rx0=\(hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\)\s*"
            r"dst0=\(hp=([0-9a-f]+)\s+tp=([0-9a-f]+)\s+st=([0-9a-f]+)\)",
            ln,
            re.I,
        )
        if m:
            phase = m.group(1)
            info["snaps"][phase] = {
                "rx1_hp": int(m.group(2), 16),
                "rx1_tp": int(m.group(3), 16),
                "rx1_st": int(m.group(4), 16),
                "rx1_misc": int(m.group(5), 16),
                "rx3_hp": int(m.group(6), 16),
                "rx3_tp": int(m.group(7), 16),
                "rx0_hp": int(m.group(8), 16),
                "rx0_tp": int(m.group(9), 16),
                "dst0_hp": int(m.group(10), 16),
                "dst0_tp": int(m.group(11), 16),
                "dst0_st": int(m.group(12), 16),
            }
            continue

        m = re.search(
            r"rxdma (rx[013]) pf:\s*cint_st=([0-9a-f]+)\s+empty=([0-9a-f]+)\s+"
            r"pf_tmr=([0-9a-f]+)\s+pf_st=([0-9a-f]+)\s+tmr_thr=([0-9a-f]+)",
            ln,
            re.I,
        )
        if m:
            info["pf"][m.group(1)] = {
                "cint_st": int(m.group(2), 16),
                "empty": int(m.group(3), 16),
                "pf_tmr": int(m.group(4), 16),
                "pf_st": int(m.group(5), 16),
                "tmr_thr": int(m.group(6), 16),
            }
            continue

        m = re.search(
            r"q6 rxdma ptrs:\s*rx1_tp\[@0147f318\]=([0-9a-f]+)\s+"
            r"dst0_hp\[@0147f320\]=([0-9a-f]+)\s+rx0_tp\[@0147f30c\]=([0-9a-f]+)\s+"
            r"rx3_tp\[@0147f31c\]=([0-9a-f]+)",
            ln,
            re.I,
        )
        if m:
            info["q6_ptrs"] = {
                "rx1_tp": int(m.group(1), 16),
                "dst0_hp": int(m.group(2), 16),
                "rx0_tp": int(m.group(3), 16),
                "rx3_tp": int(m.group(4), 16),
            }
    return info


def scan_hwio_sites(asm_files: list[pathlib.Path]) -> dict[int, list[dict]]:
    """Find all 0xe0940000..0xe0947fff constants and classify nearby writes."""
    imm_re = re.compile(r"immext\(#(-?0x[0-9a-fA-F]+)\)|##(-?0x[0-9a-fA-F]+)")
    addr_re = re.compile(r"^\s*([0-9a-fA-F]+):")
    write_re = re.compile(r"mem[whb]\([^)]*\)\s*(?:[|&^+-]?=)|(?:set|clr)bit\(")
    by_reg: dict[int, list[dict]] = {}
    for path in asm_files:
        lines = path.read_bytes().decode("latin1").splitlines()
        for idx, ln in enumerate(lines):
            for m in imm_re.finditer(ln):
                tok = m.group(1) or m.group(2)
                if m.group(1) and idx + 1 < len(lines) and "##" in lines[idx + 1]:
                    # Skip immext prefix line when the paired ## line carries the exact constant.
                    continue
                val = parse_hex_u32(tok)
                if 0xE0940000 <= val <= 0xE0947FFF:
                    am = addr_re.match(ln)
                    pc = int(am.group(1), 16) if am else 0
                    window = lines[idx : min(len(lines), idx + 8)]
                    is_write = any(write_re.search(w) for w in window)
                    by_reg.setdefault(val, []).append(
                        {
                            "file": path.name,
                            "pc": pc,
                            "write_nearby": is_write,
                            "line": ln.strip(),
                        }
                    )
    return by_reg


def parse_boot_q6dump_words(log_path: pathlib.Path, tag: str) -> dict[int, int]:
    words: dict[int, int] = {}
    pat = re.compile(rf"q6dump {re.escape(tag)} @([0-9a-fA-F]+):((?:\s+[0-9a-fA-F]{{8}})+)")
    for ln in log_path.read_bytes().decode("latin1").splitlines():
        m = pat.search(ln)
        if m:
            base = int(m.group(1), 16)
            for i, tok in enumerate(m.group(2).split()):
                words[base + 4 * i] = int(tok, 16)
    return words


def parse_dst0_ring_entries(log_path: pathlib.Path) -> list[tuple[int, list[int]]]:
    entries: list[tuple[int, list[int]]] = []
    pat = re.compile(r"q6 dst_ring\[0\]\.ring @014a9ec0 \[\+([0-9a-fA-F]+)\]:((?:\s+[0-9a-fA-F]{8})+)")
    for ln in log_path.read_bytes().decode("latin1").splitlines():
        m = pat.search(ln)
        if m:
            off = int(m.group(1), 16)
            ws = [int(tok, 16) for tok in m.group(2).split()]
            entries.append((off, ws))
    return entries


def load_android_hram(scan_dir: pathlib.Path, prefix: str) -> bytes:
    buf = bytearray()
    for i in range(10):
        buf.extend((scan_dir / f"{prefix}_hram_{i:02d}.bin").read_bytes())
    return bytes(buf)


def decode_ring_slots_from_dict(hram_words: dict[int, int], base: int, count: int = 32) -> list[tuple[int, int]]:
    return [(hram_words.get(base + i * 8, 0), hram_words.get(base + i * 8 + 4, 0)) for i in range(count)]


def decode_ring_slots_from_bytes(hram_bytes: bytes, base: int, count: int = 32) -> list[tuple[int, int]]:
    off = base - HRAM_BASE
    return [struct.unpack_from("<II", hram_bytes, off + i * 8) for i in range(count)]


def summarize_pool(slots: list[tuple[int, int]]) -> dict:
    nonzero = [(i, w0, w1) for i, (w0, w1) in enumerate(slots) if w0 or w1]
    u0 = sorted({w0 for _, w0, _ in nonzero})
    diffs = sorted({b - a for a, b in zip(u0, u0[1:])}) if len(u0) > 1 else []
    seq_w0 = [w0 for _, w0, _ in nonzero]
    # Check out-of-order recycling after initial unique batch
    out_of_order = False
    if len(nonzero) > len(u0) and len(u0) > 0:
        initial = seq_w0[: len(u0)]
        for idx in range(len(u0), len(seq_w0)):
            if seq_w0[idx] != initial[idx % len(u0)]:
                out_of_order = True
                break
    return {
        "nonzero": len(nonzero),
        "unique_count": len(u0),
        "unique_addrs": u0,
        "diffs": diffs,
        "has_duplicates": len(nonzero) > len(u0),
        "out_of_order_recycle": out_of_order,
    }


def read_elf_u32(elf_path: pathlib.Path, va: int) -> int:
    data = elf_path.read_bytes()
    e_phoff = struct.unpack_from("<I", data, 28)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 42)
    for i in range(e_phnum):
        p_type, p_off, p_vaddr, _, p_filesz, _, _, _ = struct.unpack_from(
            "<8I", data, e_phoff + i * e_phentsize
        )
        if p_type == 1 and p_vaddr <= va and va + 4 <= p_vaddr + p_filesz:
            return struct.unpack_from("<I", data, p_off + (va - p_vaddr))[0]
    raise KeyError(f"VA 0x{va:08x} not mapped in {elf_path}")


def run_selftest() -> None:
    # 1. 0x18d6cc8 ring-map simulation
    require(sim_18d6cc8(0x3FF, 0x1E, 1) == 0x09249249, "MAC0 553c sim mismatch")
    require(sim_18d6cc8(0x1FF, 0x1B, 1) == 0x01249249, "MAC0 5540 sim mismatch")
    require(sim_18d6cc8(0x3FF, 0x1E, 4) == 0x24924924, "MAC1 673c sim mismatch")
    require(sim_18d6cc8(0x1FF, 0x1B, 4) == 0x04924924, "MAC1 6740 sim mismatch")
    require(sim_18d6cc8(0x3FF, 0x1E, 0) == 0x00000000, "idx2 4060 sim mismatch")
    require(sim_18d6cc8(0x1FF, 0x1B, 3) == 0x036DB6DB, "idx2 4064 pre-mask sim mismatch")

    # 2. Signed negative immediate -> u32
    require(parse_hex_u32("-0x1f6bcfe8") == 0xE0943018, "signed imm u32 conversion failed")
    require(parse_hex_u32("-0x1f6baacc") == 0xE0945534, "signed imm 5534 failed")

    # 3. Log parser (modern + Boot 66 legacy)
    sample_modern = [
        "1938 PianoWifi: level 6: rxdma rx1 hw: r2 hp=0000003e tp=00000000 r0 base=01484aa8/00004010 id=00000002 st=003c0002 misc=00008040 tp_addr=0147f318/00000010 cint=00040000/00000008 [+19371 ms]",
        "1941 PianoWifi: level 6: rxdma ctl: 4000=00000800 401c=00000800 4058=00000240 5500=00000350 5534=00000080 5538=00000002 553c=09249249 5540=01249249 [+19372 ms]",
        "2072 PianoWifi: crash: q6 rxdma ptrs: rx1_tp[@0147f318]=00000000 dst0_hp[@0147f320]=000000a8 rx0_tp[@0147f30c]=0000002a rx3_tp[@0147f31c]=00000000 rx3_r0=e09424b0",
    ]
    parsed = parse_rxdma_log_lines(sample_modern)
    require(parsed["ctl"]["553c"] == 0x09249249, "ctl 553c parse failed")
    require(parsed["rings"]["rx1"]["st"] == 0x003C0002, "rx1 st parse failed")
    require(parsed["q6_ptrs"]["rx0_tp"] == 0x2A, "q6_ptrs parse failed")

    sample_b66 = [
        "1690 PianoWifi: level 6: rxdma rx1 hw: r2 hp=0000003e tp=00000000 r0 base=01484aa8/00004010 id=00000002 misc=003e0000 tp_addr=deadc0de/0147f318 int=00000010/deadc0de",
    ]
    parsed66 = parse_rxdma_log_lines(sample_b66)
    require(parsed66["legacy_boot66"] and parsed66["rings"]["rx1"]["tp_lo"] == 0x0147F318, "b66 parse failed")

    # 4. Pool summary helper
    synth_slots = [(0x1000 + i * 0x80, 0x1) for i in range(4)] + [(0x1000, 0x1), (0x1100, 0x1)] + [(0, 0)] * 26
    s = summarize_pool(synth_slots)
    require(s["nonzero"] == 6 and s["unique_count"] == 4 and s["has_duplicates"] and s["out_of_order_recycle"], "pool summary failed")

    # 5. Repo-output guard
    blocked = False
    try:
        check_out_outside_repo(ROOT / "should-not-write.txt")
    except SystemExit:
        blocked = True
    require(blocked, "repo output guard did not trigger")

    print("wifi-rxdma-hwcfg selftest: all passed")


def main() -> int:
    ap = argparse.ArgumentParser(description="Offline RXDMA HW register, ring-map, pool & TP-writeback audit")
    ap.add_argument("--selftest", action="store_true", help="Run self-tests without private data")
    ap.add_argument("--cache", type=pathlib.Path, help="Scratch directory with seg*.asm and q6rom/rom_*.asm")
    ap.add_argument("--logs", type=pathlib.Path, default=DEFAULT_LOGS, help="Private dump directory")
    ap.add_argument("--fw", type=pathlib.Path, default=DEFAULT_FW, help="Path to amss20.bin")
    ap.add_argument("--out", type=pathlib.Path, help="Optional report file path (must be outside repo)")
    ap.add_argument("--check", action="store_true", help="Assert all verified invariants")
    args = ap.parse_args()

    if args.selftest:
        run_selftest()
        return 0

    if args.out is not None:
        check_out_outside_repo(args.out)

    out_lines: list[str] = []
    emit = out_lines.append

    # (a) Log register table across Boot 66..75 *-wifi.log
    logs = sorted(
        p for p in args.logs.glob("boot*-wifi.log") if re.match(r"boot(6[6-9]|7[0-9])", p.name)
    )
    emit("=== (a) RXDMA Hardware Register Snapshots (Boot 66..75 *-wifi.log) ===")
    parsed_logs: dict[str, dict] = {}
    for p in logs:
        lines = p.read_bytes().decode("latin1").splitlines()
        info = parse_rxdma_log_lines(lines)
        if info["ctl"] or info["rings"]:
            parsed_logs[p.name] = info
            ctl = info["ctl"] or {}
            rx1 = info["rings"].get("rx1", {})
            rx0 = info["rings"].get("rx0", {})
            rx3 = info["rings"].get("rx3", {})
            dst0 = info["rings"].get("dst0", {})
            q6 = info["q6_ptrs"] or {}
            emit(
                f"  {p.name:24s} ctl401c={ctl.get('401c', -1):04x} 553c={ctl.get('553c', -1):08x} "
                f"5540={ctl.get('5540', -1):08x} | rx1(hp={rx1.get('hp', -1):02x} tp={rx1.get('tp', -1):02x} "
                f"st={rx1.get('st', -1):08x} misc={rx1.get('misc') if rx1.get('misc') is not None else -1:04x}) "
                f"| rx0_tp_q6={q6.get('rx0_tp', -1):02x} dst0_hp={dst0.get('hp', -1):02x}"
                + (
                    f" | rx0(hp={rx0['hp']:02x} tp={rx0['tp']:02x} cint={rx0['cint0']:08x}/{rx0['cint1']:x})"
                    if rx0
                    else ""
                )
                + (
                    f" | rx3(hp={rx3['hp']:02x} tp={rx3['tp']:02x} st={rx3['st']:08x} cint={rx3['cint0']:08x}/{rx3['cint1']:x})"
                    if rx3
                    else ""
                )
            )

    if args.check:
        require("boot75-wifi.log" in parsed_logs and "boot74b-retry1-wifi.log" in parsed_logs, "missing Boot 74b/75 logs")
        for name, info in parsed_logs.items():
            ctl = info["ctl"]
            require(ctl is not None, f"{name}: missing ctl")
            require(ctl["4000"] == 0x800, f"{name}: 4000 != 0x800")
            require(ctl["4058"] == 0x240, f"{name}: 4058 != 0x240")
            require(ctl["5500"] == 0x350, f"{name}: 5500 != 0x350")
            require(ctl["5534"] == 0x80, f"{name}: 5534 != 0x80")
            require(ctl["5538"] == 0x2, f"{name}: 5538 != 0x2")
            require(ctl["553c"] == 0x09249249, f"{name}: 553c != 0x09249249")
            require(ctl["5540"] == 0x01249249, f"{name}: 5540 != 0x01249249")
            if name in ("boot69-wifi.log", "boot70-wifi.log", "boot71-retry1-wifi.log"):
                require(ctl["401c"] == 0x0, f"{name}: expected 401c == 0 pre-MAC1")
            else:
                require(ctl["401c"] == 0x800, f"{name}: expected 401c == 0x800")
            # R2 TP is always 0 across all source rings (including active rx0)
            for rn in ("rx0", "rx1", "rx3", "rx4"):
                if rn in info["rings"]:
                    require(info["rings"][rn]["tp"] == 0, f"{name}: unexpected non-zero R2 TP on {rn}")
        b75 = parsed_logs["boot75-wifi.log"]
        b74b = parsed_logs["boot74b-retry1-wifi.log"]
        b73 = parsed_logs["boot73-wifi.log"]
        require(b75["rings"]["rx1"]["st"] == 0x003C0002 and b75["rings"]["rx3"]["st"] == 0x003C0002, "Boot 75 rx1/rx3 st mismatch")
        require(b74b["rings"]["rx1"]["st"] == 0x003E0000 and b74b["rings"]["rx3"]["st"] == 0x003E0000, "Boot 74b rx1/rx3 st mismatch")
        require(b73["rings"]["rx1"]["st"] == 0x00360008, "Boot 73 rx1 st mismatch")
        require(b74b["snaps"]["before-scan"]["rx1_misc"] == 0x80C0 and b74b["snaps"]["after-scan"]["rx1_misc"] == 0x8040, "Boot 74b MISC bit7 transition mismatch")
        require(b75["rings"]["rx0"]["misc"] == 0x8040 and b75["rings"]["rx1"]["misc"] == 0x8040 and b75["rings"]["rx3"]["misc"] == 0x8040, "Boot 75 MISC mismatch")
        require(b75["q6_ptrs"]["rx0_tp"] == 0x2A and b74b["q6_ptrs"]["rx0_tp"] == 0x30, "rx0 HRAM tp mismatch")

    # (b) HWIO 0xe0940000..0xe0947fff write-site enumeration
    emit("\n=== (b) RXDMA HWIO (0xe0940000..0xe0947fff) Constant & Write Sites ===")
    if args.cache and args.cache.exists():
        asm_files = sorted(args.cache.glob("seg*.asm")) + sorted((args.cache / "q6rom").glob("rom_*.asm"))
        hwio_sites = scan_hwio_sites(asm_files)
        focus_regs = (
            0xE0942000, 0xE0942010, 0xE0942168, 0xE0942178, 0xE09421F0,
            0xE0942258, 0xE09424B0, 0xE0944000, 0xE0944064, 0xE0944078,
            0xE0945500, 0xE0945534, 0xE0945538, 0xE0945540, 0xE0946700,
            0xE0946738, 0xE094673C, 0xE0946740,
        )
        emit(f"  Scanned {len(asm_files)} asm files; unique 0xe094xxxx constants: {len(hwio_sites)}")
        for reg in focus_regs:
            hits = hwio_sites.get(reg, [])
            desc = ", ".join(f"{h['file']}@0x{h['pc']:x}{'(W)' if h['write_nearby'] else ''}" for h in hits[:6])
            emit(f"  0x{reg:08x} ({len(hits):2d}): {desc}")
        if args.check:
            require(len(hwio_sites) >= 40, "too few 0xe094xxxx sites scanned")
            require(any(h["pc"] == 0x189C170 for h in hwio_sites.get(0xE094673C, [])), "missing 0x189c170 673c write")
            require(any(h["pc"] == 0x189C184 for h in hwio_sites.get(0xE0946740, [])), "missing 0x189c184 6740 write")
            require(any(h["pc"] == 0x1E54B24 for h in hwio_sites.get(0xE0945538, [])), "missing 0x1e54b24 5538 write")
            require(any(h["pc"] == 0x14C69E0 for h in hwio_sites.get(0xE0942178, [])), "missing 0x14c69e0 2178 site")
    else:
        emit("  (skipped: --cache not provided)")

    # (c) Pool ownership & dst0 evidence
    emit("\n=== (c) Pool Ownership & dst_ring[0] Evidence (Boot 74b-r1 / Boot 75 / Android C1 & S) ===")
    b75_hram = parse_boot_q6dump_words(args.logs / "boot75-wifi.log", "hram")
    scan_dir = args.logs / "android-athdiag-scan-20261213"
    c1_hram = load_android_hram(scan_dir, "c1")
    s_hram = load_android_hram(scan_dir, "s")

    pool_sets: dict[str, dict[str, set[int]]] = {}
    for rname, base, exp_u, exp_stride in RING_POOLS:
        s_b75 = summarize_pool(decode_ring_slots_from_dict(b75_hram, base))
        s_c1 = summarize_pool(decode_ring_slots_from_bytes(c1_hram, base))
        s_s = summarize_pool(decode_ring_slots_from_bytes(s_hram, base))
        pool_sets[rname] = {
            "b75": set(s_b75["unique_addrs"]),
            "c1": set(s_c1["unique_addrs"]),
            "s": set(s_s["unique_addrs"]),
        }
        emit(
            f"  {rname:7s} @0x{base:08x}: B75(non0={s_b75['nonzero']:2d}/32, uniq={s_b75['unique_count']:2d}, "
            f"dup={s_b75['has_duplicates']}, ooo={s_b75['out_of_order_recycle']}) | "
            f"C1(non0={s_c1['nonzero']:2d}/32, uniq={s_c1['unique_count']:2d}) | "
            f"S(non0={s_s['nonzero']:2d}/32, uniq={s_s['unique_count']:2d}) | "
            f"range=0x{s_b75['unique_addrs'][0]:08x}..0x{s_b75['unique_addrs'][-1]:08x} stride=0x{exp_stride:x}"
        )
        if args.check:
            require(s_b75["unique_count"] == exp_u, f"{rname} B75 unique count != {exp_u}")
            require(s_b75["diffs"] == [exp_stride], f"{rname} B75 stride != 0x{exp_stride:x}")
            require(
                pool_sets[rname]["b75"] == pool_sets[rname]["c1"] == pool_sets[rname]["s"],
                f"{rname} pool address set mismatch across B75/C1/S",
            )

    rx3_pool = pool_sets["rx3.m0"]["b75"]
    for log_name in ("boot74b-retry1-wifi.log", "boot75-wifi.log"):
        entries = parse_dst0_ring_entries(args.logs / log_name)
        in_rx3 = sum(1 for _, ws in entries if ws and ws[0] in rx3_pool)
        emit(
            f"  dst_ring[0].ring ({log_name}): {len(entries)} entries dumped, "
            f"{in_rx3}/{len(entries)} W0 in rx3.m0 pool (0x{min(ws[0] for _, ws in entries):08x}..0x{max(ws[0] for _, ws in entries):08x})"
        )
        if args.check:
            require(len(entries) == 8 and in_rx3 == 8, f"{log_name}: dst0 W0 not all in rx3.m0 pool")

    if args.check:
        s_rx1_b75 = summarize_pool(decode_ring_slots_from_dict(b75_hram, 0x01484AA8))
        s_rx3_b75 = summarize_pool(decode_ring_slots_from_dict(b75_hram, 0x01484BB0))
        require(
            s_rx1_b75["nonzero"] == 31 and s_rx1_b75["unique_count"] == 12
            and s_rx1_b75["has_duplicates"] and s_rx1_b75["out_of_order_recycle"],
            "Boot 75 rx1.m0 recycling invariant failed",
        )
        require(
            s_rx3_b75["nonzero"] == 31 and s_rx3_b75["unique_count"] == 12 and s_rx3_b75["has_duplicates"],
            "Boot 75 rx3.m0 recycling invariant failed",
        )

    # (d) 0x018d6cc8 simulation
    emit("\n=== (d) wal_rx_ring_setup (0x018d6cc8) Ring-Map Simulation ===")
    m0_553c = sim_18d6cc8(0x3FF, 0x1E, 1)
    m0_5540 = sim_18d6cc8(0x1FF, 0x1B, 1)
    m1_673c = sim_18d6cc8(0x3FF, 0x1E, 4)
    m1_6740 = sim_18d6cc8(0x1FF, 0x1B, 4)
    emit(f"  MAC0 idx=1: 0xe094553c = 0x{m0_553c:08x}, 0xe0945540 = 0x{m0_5540:08x} (matches Boot 66..75 logs)")
    emit(f"  MAC1 idx=1: 0xe094673c = 0x{m1_673c:08x}, 0xe0946740 = 0x{m1_6740:08x} (derived, HWIO unread)")
    if args.check:
        require(m0_553c == 0x09249249 and m0_5540 == 0x01249249, "MAC0 ring-map sim mismatch")
        require(m1_673c == 0x24924924 and m1_6740 == 0x04924924, "MAC1 ring-map sim mismatch")

    # (e) [0x0141d000] target & rx_ring.hw +0x1c / TP writeback comparison
    emit("\n=== (e) TP Writeback Path: [0x0141d000] Target & rx_ring.hw +0x14..+0x28 / +0x70..+0x88 ===")
    tgt_d000 = read_elf_u32(args.fw, 0x0141D000)
    emit(f"  amss20.bin [0x0141d000] = 0x{tgt_d000:08x} (hal_srng_setup_intr_config in rom_01e54800.asm)")
    if args.check:
        require(tgt_d000 == 0x01E54C98, f"[0x0141d000] != 0x01e54c98 (got 0x{tgt_d000:08x})")
        if args.cache and args.cache.exists():
            rom_txt = (args.cache / "q6rom" / "rom_01e54800.asm").read_text(errors="replace")
            require("1e54c98:" in rom_txt and "memw(r19+#0x30)" in rom_txt and "memw(r19+#0x34)" in rom_txt, "missing 0x01e54c98 R0+0x30/34 writes")

    b75_rxhw = parse_boot_q6dump_words(args.logs / "boot75-wifi.log", "rxhw")
    c1_rxhw = (scan_dir / "c1_rxhw.bin").read_bytes()
    s_rxhw = (scan_dir / "s_rxhw.bin").read_bytes()

    def rxhw_w(buf: bytes, va: int) -> int:
        return struct.unpack_from("<I", buf, va - RXHW_BASE)[0]

    check_offs = (0x14, 0x18, 0x1C, 0x20, 0x24, 0x28, 0x70, 0x74, 0x88)
    for rname, base in RXHW_ENTRIES:
        wb = [b75_rxhw.get(base + o, 0) for o in check_offs]
        wc = [rxhw_w(c1_rxhw, base + o) for o in check_offs]
        ws = [rxhw_w(s_rxhw, base + o) for o in check_offs]
        eq = (wb == wc == ws)
        emit(
            f"  {rname:7s} +1c={wb[2]:02x} +20={wb[3]:08x} +28={wb[5]:08x} "
            f"+70={wb[6]:08x} +74={wb[7]:08x} +88={wb[8]:02x} B75==C1==S:{eq}"
        )
        if args.check and rname.startswith(("rx0.", "rx1.", "rx3.")):
            require(wb[2] == 0x8, f"{rname}: +0x1c != 0x8")
            require(eq, f"{rname}: B75/C1/S mismatch on static TP/intr fields")

    report = "\n".join(out_lines) + "\n"
    if args.out is not None:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(report, encoding="utf-8")
    else:
        sys.stdout.write(report)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
