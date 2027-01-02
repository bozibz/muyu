#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare Android stock C1 (connected) / S (scan-only) / C2 (reconnected) athdiag dumps against macOS Boot 75 RDDM."""

from __future__ import annotations

import argparse
import importlib.util
import re
import struct
import sys
import tempfile
from pathlib import Path

TP_OFFSETS: tuple[tuple[int, str], ...] = (
    (0x0C, "rx0.m0"),
    (0x10, "310"),
    (0x14, "rx0.m1"),
    (0x18, "rx1.m0"),
    (0x1C, "rx3.m0"),
    (0x20, "dst0.m0"),
    (0x24, "rx1.m1"),
    (0x28, "rx3.m1"),
    (0x2C, "dst0.m1"),
    (0x38, "rx2.m0"),
    (0x3C, "rx2.m1"),
)

CTXT_BASE = 0x01630000
CTXT_CHUNK_LEN = 0x1800
CTXT_CHUNKS = 2
CTXT_TAIL_ADDR = 0x01630E00
CTXT_TAIL_LEN = 0x100

RXHW_BASE = 0x015189E0
RXHW_LEN = 0x0E60
REGION_BASE = 0x01561800
REGION_LEN = 0x0600
ALLOW_BASE = 0x01533940
ALLOW_LEN = 0x0100
TP_BASE = 0x0147F300
TP_LEN = 0x40
HRAM_BASE = 0x0147F000
HRAM_LEN = 0xF000
HRAM_CHUNK_LEN = 0x1800
HRAM_CHUNKS = 10

RXHW_COLS: tuple[int, ...] = (0x08, 0x20, 0x38, 0x3C, 0x40, 0x70, 0x74, 0x90, 0x94)

FOCUS_CLUSTERS: tuple[tuple[str, int, int], ...] = (
    ("#16 tp_area", 0x0147F2CC, 0x0147F340),
    ("#08 unknown_fdc0", 0x0147FDC0, 0x0147FEF4),
    ("#15 cb_01d5db38", 0x0148013C, 0x014801E4),
    ("#27 word_f000", 0x0147F000, 0x0147F008),
    ("#25 flag_f508", 0x0147F504, 0x0147F510),
    ("#28 flag_f58c", 0x0147F588, 0x0147F594),
    ("#29 flag_fca4", 0x0147FCA0, 0x0147FCAC),
    ("#03 rx1_rx3_desc", 0x01484AA8, 0x01484EC8),
    ("#14 wmi_fwlog", 0x0148034C, 0x0148041C),
)

B75_RING_RE = re.compile(
    r"crash:\s+q6 rx ring @([0-9a-fA-F]{8}) ctx ([0-9a-fA-F]{8}) idx (\d+) \[\+([0-9a-fA-F]{2})\]:\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})"
)
B75_CTXT_RE = re.compile(
    r"crash:\s+q6 rx_ctxt @([0-9a-fA-F]{8}) \[\+([0-9a-fA-F]{3})\]:\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})"
)
B75_TAIL_RE = re.compile(
    r"crash:\s+q6 rx_ctxt_tail @([0-9a-fA-F]{8}) \[\+([0-9a-fA-F]{3})\]:\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})"
)


def load_sibling_module(filename: str, modname: str):
    path = Path(__file__).resolve().with_name(filename)
    spec = importlib.util.spec_from_file_location(modname, path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def parse_rddm_constants(header_path: Path | None = None) -> dict[str, int]:
    if header_path is None:
        header_path = Path(__file__).resolve().parents[3] / "drivers/soc/wifi/PianoWifi/WifiRddm.h"
    text = header_path.read_text(errors="replace")
    want = ("kQ6RxRingCb", "kQ6RxRingCbAt", "kQ6RxRingBytes", "kQ6RxRingArrayAt")
    out: dict[str, int] = {}
    for name in want:
        m = re.search(rf"\b{name}\s*=\s*(0x[0-9a-fA-F]+|\d+)u?\b", text)
        if not m:
            raise ValueError(f"failed to parse {name} from {header_path}")
        out[name] = int(m.group(1), 0)
    return out


def u32(buf: bytes | bytearray, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def read_checked(path: Path, expected_len: int, errors: list[str], optional: bool = False) -> bytes | None:
    if not path.is_file():
        if not optional:
            errors.append(f"missing: {path.name}")
        return None
    data = path.read_bytes()
    if len(data) != expected_len:
        errors.append(f"wrong size: {path.name} got {len(data)}, expected {expected_len}")
        return None
    return data


def load_chunked(sample_dir: Path, prefix: str, count: int, chunk_len: int, errors: list[str]) -> bytes | None:
    parts: list[bytes] = []
    ok = True
    for i in range(count):
        d = read_checked(sample_dir / f"{prefix}_{i:02d}.bin", chunk_len, errors)
        if d is None:
            ok = False
        else:
            parts.append(d)
    return b"".join(parts) if ok else None


def decode_rxhw_rings(rxhw_buf: bytes | bytearray) -> list[tuple[str, int, list[int]]]:
    out: list[tuple[str, int, list[int]]] = []
    for kind, tbl_base, indices in (("rx", 0x015189F8, range(5)), ("dst", 0x01519250, (0, 2))):
        for idx in indices:
            for mac in range(2):
                addr = tbl_base + idx * 0x130 + mac * 0x98
                rel = addr - RXHW_BASE
                if rel < 0 or rel + 0x98 > len(rxhw_buf):
                    continue
                words38 = list(struct.unpack_from("<38I", rxhw_buf, rel))
                out.append((f"{kind}{idx}.m{mac}", addr, words38))
    return out


def find_q6_rx_rings(buf: bytes | bytearray, base: int, consts: dict[str, int]) -> list[int]:
    cb = consts["kQ6RxRingCb"]
    cb_at = consts["kQ6RxRingCbAt"]
    ring_bytes = consts["kQ6RxRingBytes"]
    found: list[int] = []
    n = len(buf)
    for pos in range(0, n - 4, 4):
        if u32(buf, pos) != cb:
            continue
        if pos < cb_at or pos - cb_at + ring_bytes > n:
            continue
        ring = base + (pos - cb_at)
        if u32(buf, pos + 4) == ring:
            found.append(ring)
    return found


def parse_boot75_rx_ctxt(log_path: Path) -> tuple[dict[tuple[int, int], list[int]], dict[int, dict[int, list[int]]], dict[int, list[int]]]:
    rings: dict[tuple[int, int], list[int]] = {}
    ctxts: dict[int, dict[int, list[int]]] = {}
    tails: dict[int, list[int]] = {}
    for line in log_path.read_text(errors="replace").splitlines():
        m = B75_RING_RE.search(line)
        if m:
            ctx = int(m.group(2), 16)
            idx = int(m.group(3), 10)
            off = int(m.group(4), 16)
            words = [int(m.group(i), 16) for i in range(5, 13)]
            buf = rings.setdefault((ctx, idx), [0] * 32)
            base_i = off // 4
            for k, w in enumerate(words):
                if base_i + k < len(buf):
                    buf[base_i + k] = w
            continue
        m = B75_CTXT_RE.search(line)
        if m:
            ctx = int(m.group(1), 16)
            off = int(m.group(2), 16)
            words = [int(m.group(i), 16) for i in range(3, 11)]
            ctxts.setdefault(ctx, {})[off] = words
            continue
        m = B75_TAIL_RE.search(line)
        if m:
            off = int(m.group(2), 16)
            words = [int(m.group(i), 16) for i in range(3, 11)]
            tails[off] = words
    return rings, ctxts, tails


def analyze(
    sample_dir: Path,
    boot75_log: Path,
    quiet: bool = False,
    header_path: Path | None = None,
) -> dict[str, object]:
    cmp_mod = load_sibling_module("wifi-q6dump-compare.py", "wifi_q6dump_compare")
    dec_mod = load_sibling_module("wifi-athdiag-decode.py", "wifi_athdiag_decode")
    rddm_consts = parse_rddm_constants(header_path)

    errors: list[str] = []

    # Parse Boot 75 log
    b75_bufs, _, _ = cmp_mod.parse_q6dump(boot75_log)
    b75_rings_log, b75_ctxts_log, b75_tail_log = parse_boot75_rx_ctxt(boot75_log)

    # Required idx-path files
    tp_groups: dict[str, list[tuple[str, bytes]]] = {"c1": [], "s": [], "c2": []}
    for grp, cnt in (("c1", 3), ("s", 5), ("c2", 2)):
        for i in range(cnt):
            name = f"{grp}_tp_{i}.bin"
            d = read_checked(sample_dir / name, TP_LEN, errors)
            if d is not None:
                tp_groups[grp].append((name, d))

    read_checked(sample_dir / "extval_idx0.bin", TP_LEN, errors)

    c1_ctxt = load_chunked(sample_dir, "c1_ctxt", CTXT_CHUNKS, CTXT_CHUNK_LEN, errors)
    s_ctxt = load_chunked(sample_dir, "s_ctxt", CTXT_CHUNKS, CTXT_CHUNK_LEN, errors)
    c1_hram = load_chunked(sample_dir, "c1_hram", HRAM_CHUNKS, HRAM_CHUNK_LEN, errors)
    s_hram = load_chunked(sample_dir, "s_hram", HRAM_CHUNKS, HRAM_CHUNK_LEN, errors)

    # Optional ext-path files (validated strictly if c1_rxhw.bin exists)
    ext_present = (sample_dir / "c1_rxhw.bin").is_file()
    ext_opt = not ext_present
    extval_hram = read_checked(sample_dir / "extval_hram.bin", TP_LEN, errors, optional=ext_opt)
    c1_rxhw = read_checked(sample_dir / "c1_rxhw.bin", RXHW_LEN, errors, optional=ext_opt)
    c1_region = read_checked(sample_dir / "c1_region.bin", REGION_LEN, errors, optional=ext_opt)
    c1_allow = read_checked(sample_dir / "c1_allow.bin", ALLOW_LEN, errors, optional=ext_opt)
    s_rxhw = read_checked(sample_dir / "s_rxhw.bin", RXHW_LEN, errors, optional=ext_opt)
    c2_rxhw = read_checked(sample_dir / "c2_rxhw.bin", RXHW_LEN, errors, optional=ext_opt)

    # ---- 1. TP table & state verdict ----
    b75_tp_off = TP_BASE - HRAM_BASE
    b75_tp = {off: u32(b75_bufs["hram"], b75_tp_off + off) for off, _ in TP_OFFSETS}

    tp_verdict: dict[str, dict[str, tuple[int, int, bool]]] = {}
    for off, label in TP_OFFSETS:
        tp_verdict[label] = {}
        for grp in ("c1", "s", "c2"):
            vals = [u32(d, off) for _, d in tp_groups[grp]]
            if vals:
                tp_verdict[label][grp] = (vals[0], vals[-1], len(set(vals)) > 1)

    if not quiet:
        print("=== 1. Q6 SRAM tp_area (0x0147f30c..0x0147f33c): Boot 75 vs Android C1 / S / C2 ===")
        hdr = f"{'sample':<13} " + " ".join(f"{lbl:>8}" for _, lbl in TP_OFFSETS)
        print(hdr)
        print(f"{'boot75':<13} " + " ".join(f"{b75_tp[off]:8x}" for off, _ in TP_OFFSETS))
        for grp in ("c1", "s", "c2"):
            for name, d in tp_groups[grp]:
                row = " ".join(f"{u32(d, off):8x}" for off, _ in TP_OFFSETS)
                print(f"{name[:-4]:<13} {row}")

        print("\n--- Per-Ring State Verdict (first -> last, changed within window?) ---")
        print(f"{'ring':<10} {'addr':<11} {'boot75':<9} {'C1 (3x1s)':<20} {'S scan-only (5x2s)':<22} {'C2 (2x1s)':<20}")
        for off, lbl in TP_OFFSETS:
            if lbl == "310":
                continue
            addr = TP_BASE + off
            parts = []
            for grp in ("c1", "s", "c2"):
                if grp in tp_verdict[lbl]:
                    v0, v1, chg = tp_verdict[lbl][grp]
                    tag = "ADV" if chg else "const"
                    parts.append(f"{v0:x}->{v1:x} ({tag})")
                else:
                    parts.append("-")
            print(f"{lbl:<10} 0x{addr:08x}  {b75_tp[off]:<9x} {parts[0]:<20} {parts[1]:<22} {parts[2]:<20}")

    # ---- 2. rx_ring / dst_ring .hw table ----
    rxhw_states: list[tuple[str, bytes | bytearray]] = [("boot75", b75_bufs["rxhw"])]
    for st_name, buf in (("c1", c1_rxhw), ("s", s_rxhw), ("c2", c2_rxhw)):
        if buf is not None:
            rxhw_states.append((st_name, buf))

    rxhw_decoded = {st: {lbl: (addr, w38) for lbl, addr, w38 in decode_rxhw_rings(buf)} for st, buf in rxhw_states}
    rxhw_stable_diffs: list[tuple[str, int, int, int]] = []  # (ring, field_off, b75_val, android_val)
    if c1_rxhw is not None and s_rxhw is not None and c2_rxhw is not None:
        for lbl, addr, b75_w in decode_rxhw_rings(b75_bufs["rxhw"]):
            w_c1 = rxhw_decoded["c1"][lbl][1]
            w_s = rxhw_decoded["s"][lbl][1]
            w_c2 = rxhw_decoded["c2"][lbl][1]
            for wi in range(38):
                if w_c1[wi] == w_s[wi] == w_c2[wi] and b75_w[wi] != w_s[wi]:
                    rxhw_stable_diffs.append((lbl, wi * 4, b75_w[wi], w_s[wi]))

    if not quiet:
        print("\n=== 2. Q6 rx_ring / dst_ring .hw Tables (Boot 75 vs C1 / S / C2) ===")
        col_hdr = " ".join(f"+{c:02x}".rjust(9) for c in RXHW_COLS)
        print(f"{'ring':<8} {'state':<7} {col_hdr}")
        for lbl, _, _ in decode_rxhw_rings(b75_bufs["rxhw"]):
            for st_name, _ in rxhw_states:
                _, w38 = rxhw_decoded[st_name][lbl]
                if not any(w38):
                    continue
                vals = " ".join(f"{w38[c // 4]:9x}" for c in RXHW_COLS)
                print(f"{lbl:<8} {st_name:<7} {vals}")
        if rxhw_stable_diffs:
            print(f"\n--- rx_ring/dst_ring .hw Full 38-Word Stable Diffs (C1 == S == C2 != Boot 75): {len(rxhw_stable_diffs)} ---")
            for lbl, foff, vb, va in rxhw_stable_diffs:
                print(f"  {lbl:<8} +0x{foff:02x}: boot75=0x{vb:08x}  android(C1=S=C2)=0x{va:08x}")
        elif ext_present:
            print("\n--- rx_ring/dst_ring .hw Full 38-Word Stable Diffs: 0 ---")

    # ---- 3. Allowlist & Region table ----
    allow_summary: dict[str, object] = {}
    region_diffs: list[tuple[int, tuple[int, int, int], tuple[int, int, int]]] = []
    if c1_allow is not None:
        a_init = u32(c1_allow, 0x01533950 - ALLOW_BASE)
        a_en = u32(c1_allow, 0x01533958 - ALLOW_BASE)
        b_init = u32(b75_bufs["allow"], 0x01533950 - ALLOW_BASE)
        b_en = u32(b75_bufs["allow"], 0x01533958 - ALLOW_BASE)
        c1_entries = []
        b_entries = []
        for i in range(16):
            rel = (0x01533950 - ALLOW_BASE) + 0x28 + i * 0x0C
            c1_e = struct.unpack_from("<3I", c1_allow, rel)
            b_e = struct.unpack_from("<3I", b75_bufs["allow"], rel)
            if any(c1_e):
                c1_entries.append((i, *c1_e))
            if any(b_e):
                b_entries.append((i, *b_e))
        allow_summary = {
            "c1_init": a_init,
            "c1_enable": a_en,
            "b75_init": b_init,
            "b75_enable": b_en,
            "c1_entries": c1_entries,
            "b75_entries": b_entries,
        }

    if c1_region is not None:
        static_map = {idx: name for idx, name, _, _, _ in dec_mod.REGION_TABLE}
        for idx in range(0x25):
            rel = (0x01561820 - REGION_BASE) + idx * 0x28
            c_row = (u32(c1_region, rel), u32(c1_region, rel + 0x10), u32(c1_region, rel + 0x24))
            b_row = (u32(b75_bufs["region"], rel), u32(b75_bufs["region"], rel + 0x10), u32(b75_bufs["region"], rel + 0x24))
            if c_row != b_row:
                region_diffs.append((idx, b_row, c_row))
        if not quiet:
            print("\n=== 3. Allowlist (0x01533950) & Region Table (0x01561820) ===")
            if c1_allow is not None:
                print(
                    f"Allowlist init/enable: Android C1 init={allow_summary['c1_init']} enable={allow_summary['c1_enable']}; "
                    f"Boot 75 init={allow_summary['b75_init']} enable={allow_summary['b75_enable']}"
                )
                print(f"Android C1 non-zero allowlist entries ({len(allow_summary['c1_entries'])}):")
                for i, fl, st, en in allow_summary["c1_entries"]:
                    print(f"  [{i:2d}] flags=0x{fl:08x} start=0x{st:08x} end=0x{en:08x}")
            print(f"Region table (37 entries) Boot 75 vs Android C1 diffs: {len(region_diffs)}")
            for idx, b_row, c_row in region_diffs:
                nm = static_map.get(idx, "?")
                print(
                    f"  idx=0x{idx:02x} ({nm}): boot75=(base=0x{b_row[0]:08x}, size=0x{b_row[1]:08x}, name=0x{b_row[2]:08x}) "
                    f"c1=(base=0x{c_row[0]:08x}, size=0x{c_row[1]:08x}, name=0x{c_row[2]:08x})"
                )

    # ---- 4. rx_ctxt comparison ----
    ctxt_rings_found: dict[str, list[tuple[int, int, int, list[int]]]] = {}
    ctxt_ae0: dict[str, dict[int, dict[int, list[int]]]] = {}
    for st_name, buf in (("c1", c1_ctxt), ("s", s_ctxt)):
        if buf is None:
            continue
        found_addrs = find_q6_rx_rings(buf, CTXT_BASE, rddm_consts)
        ring_list: list[tuple[int, int, int, list[int]]] = []
        ctx_set: set[int] = set()
        for raddr in found_addrs:
            rel = raddr - CTXT_BASE
            words30 = list(struct.unpack_from("<30I", buf, rel))
            ctx = words30[0]
            ctx_set.add(ctx)
            delta = raddr - (ctx + rddm_consts["kQ6RxRingArrayAt"])
            idx = delta // rddm_consts["kQ6RxRingBytes"] if delta >= 0 and delta % rddm_consts["kQ6RxRingBytes"] == 0 else -1
            ring_list.append((raddr, ctx, idx, words30))
        ctxt_rings_found[st_name] = ring_list
        ae0_map: dict[int, dict[int, list[int]]] = {}
        for ctx in sorted(ctx_set):
            ae0_map[ctx] = {}
            for off in (0xAE0, 0xB00, 0xB20, 0xB40):
                rel = (ctx + off) - CTXT_BASE
                if 0 <= rel and rel + 32 <= len(buf):
                    ae0_map[ctx][off] = list(struct.unpack_from("<8I", buf, rel))
        ctxt_ae0[st_name] = ae0_map

    if not quiet:
        print("\n=== 4. Q6 rx_ctxt & rx_ring Entries (0x01630000..0x01633000): Boot 75 vs Android C1 / S ===")
        print(
            f"WifiRddm.h rule: cb=0x{rddm_consts['kQ6RxRingCb']:08x} @+0x{rddm_consts['kQ6RxRingCbAt']:x}, "
            f"size=0x{rddm_consts['kQ6RxRingBytes']:x}, array=+0x{rddm_consts['kQ6RxRingArrayAt']:x}"
        )
        for st_name in ("c1", "s"):
            rl = ctxt_rings_found.get(st_name, [])
            ctxs = sorted({ctx for _, ctx, _, _ in rl})
            print(f"  Android {st_name}: found {len(rl)} rings across rx_ctxt {[hex(c) for c in ctxs]}")
        print(f"  Boot 75 log: {len(b75_rings_log)} rings across rx_ctxt {[hex(c) for c in sorted(b75_ctxts_log)]}")

        # Print ring entries side by side (mac0 = first ctx, mac1 = second ctx)
        b75_ctxs = sorted({c for c, _ in b75_rings_log})
        c1_ctxs = sorted({ctx for _, ctx, _, _ in ctxt_rings_found.get("c1", [])})
        s_ctxs = sorted({ctx for _, ctx, _, _ in ctxt_rings_found.get("s", [])})
        c1_by_mac_idx = {(c1_ctxs.index(ctx), idx): (raddr, w) for raddr, ctx, idx, w in ctxt_rings_found.get("c1", [])}
        s_by_mac_idx = {(s_ctxs.index(ctx), idx): (raddr, w) for raddr, ctx, idx, w in ctxt_rings_found.get("s", [])}
        b75_by_mac_idx = {(b75_ctxs.index(ctx), idx): (ctx, w[:30]) for (ctx, idx), w in b75_rings_log.items()}

        print("\n--- rx_ring[idx] Key Fields (+0c hw, +10 base, +18 size, +20 hp_p, +28/2c cnt, +30 buf, +34/38/3c, +6c/70/74) ---")
        for mac in range(2):
            for idx in range(5):
                for st_name, src in (("b75", b75_by_mac_idx), ("c1", c1_by_mac_idx), ("s", s_by_mac_idx)):
                    if (mac, idx) not in src:
                        continue
                    _, w = src[(mac, idx)]
                    print(
                        f"  m{mac}.rx{idx} {st_name:<3}: hw={w[3]:08x} base={w[4]:08x} sz={w[6]:x} "
                        f"+20={w[8]:08x} +28={w[10]:x}/{w[11]:x} +30={w[12]:08x} "
                        f"+34={w[13]:08x} +38={w[14]:08x} +3c={w[15]:x} +6c={w[27]:08x} +70={w[28]:x}/{w[29]:x}"
                    )

        print("\n--- rx_ctxt +0xae0..+0xb5f (Boot 75 vs Android C1 / S) ---")
        for mac in range(2):
            for off in (0xAE0, 0xB00, 0xB20, 0xB40):
                rows = []
                if mac < len(b75_ctxs) and off in b75_ctxts_log.get(b75_ctxs[mac], {}):
                    rows.append(("b75", b75_ctxs[mac], b75_ctxts_log[b75_ctxs[mac]][off]))
                if mac < len(c1_ctxs) and off in ctxt_ae0.get("c1", {}).get(c1_ctxs[mac], {}):
                    rows.append(("c1", c1_ctxs[mac], ctxt_ae0["c1"][c1_ctxs[mac]][off]))
                if mac < len(s_ctxs) and off in ctxt_ae0.get("s", {}).get(s_ctxs[mac], {}):
                    rows.append(("s", s_ctxs[mac], ctxt_ae0["s"][s_ctxs[mac]][off]))
                for st_name, ctx_a, ws in rows:
                    print(f"  m{mac} {st_name:<3} @{ctx_a:08x}[+{off:03x}]: " + " ".join(f"{x:08x}" for x in ws))

        if b75_tail_log and c1_ctxt is not None and s_ctxt is not None:
            print(f"\n--- rx_ctxt_tail @0x{CTXT_TAIL_ADDR:08x} (Boot 75 vs Android C1 / S) ---")
            for off in sorted(b75_tail_log):
                bw = b75_tail_log[off]
                rel = (CTXT_TAIL_ADDR + off) - CTXT_BASE
                cw = list(struct.unpack_from("<8I", c1_ctxt, rel))
                sw = list(struct.unpack_from("<8I", s_ctxt, rel))
                if any(bw) or any(cw) or any(sw):
                    print(f"  b75 [+{off:03x}]: " + " ".join(f"{x:08x}" for x in bw))
                    print(f"  c1  [+{off:03x}]: " + " ".join(f"{x:08x}" for x in cw))
                    print(f"  s   [+{off:03x}]: " + " ".join(f"{x:08x}" for x in sw))

    # Build dual-MAC rx_ctxt state bits (+0xaf4/+0xaf8/+0xafc) & #0x41 pause/resume (+0xc04..+0xc10)
    ctxt_pause_state: dict[tuple[str, int], dict[str, int | None]] = {}
    b75_ctxs_all = sorted(b75_ctxts_log)
    for mac in range(2):
        ae0 = b75_ctxts_log.get(b75_ctxs_all[mac], {}).get(0xAE0) if mac < len(b75_ctxs_all) else None
        rec: dict[str, int | None] = {
            "af4": ae0[5] if ae0 else None,
            "af8": ae0[6] if ae0 else None,
            "afc": ae0[7] if ae0 else None,
            "c04": None,
            "c08": None,
            "c0c": None,
            "c10": None,
        }
        # Boot 75 rx_ctxt_tail @0x01630e00 is MAC0 (0x01630240) + 0xbc0; tail +0x44..0x50 == rx_ctxt +0xc04..+0xc10
        if mac == 0 and 0x40 in b75_tail_log:
            t40 = b75_tail_log[0x40]
            rec["c04"], rec["c08"], rec["c0c"], rec["c10"] = t40[1], t40[2], t40[3], t40[4]
        ctxt_pause_state[("b75", mac)] = rec

    for st_name, buf in (("c1", c1_ctxt), ("s", s_ctxt)):
        if buf is None:
            continue
        ctxs_st = sorted({ctx for _, ctx, _, _ in ctxt_rings_found.get(st_name, [])})
        for mac, ctx_a in enumerate(ctxs_st[:2]):
            def _rd(off: int) -> int | None:
                rel = (ctx_a + off) - CTXT_BASE
                return u32(buf, rel) if 0 <= rel and rel + 4 <= len(buf) else None

            ctxt_pause_state[(st_name, mac)] = {
                "af4": _rd(0xAF4),
                "af8": _rd(0xAF8),
                "afc": _rd(0xAFC),
                "c04": _rd(0xC04),
                "c08": _rd(0xC08),
                "c0c": _rd(0xC0C),
                "c10": _rd(0xC10),
            }

    if not quiet:
        print("\n--- Dual-MAC rx_ctxt State Bits (+0xaf4/+0xaf8/+0xafc) & #0x41 Pause/Resume (+0xc04..+0xc10) ---")
        print(f"  {'mac':<4} {'state':<6} {'+af4':<9} {'+af8':<9} {'+afc':<9} {'+c04(p)':<9} {'+c08(ts)':<10} {'+c0c(r)':<9} {'+c10(ts)':<10}")
        for mac in range(2):
            for st_name in ("b75", "c1", "s"):
                rec = ctxt_pause_state.get((st_name, mac))
                if not rec:
                    continue
                def _fh(v: int | None) -> str:
                    return f"0x{v:x}" if v is not None else "-"
                print(
                    f"  m{mac:<3} {st_name:<6} {_fh(rec['af4']):<9} {_fh(rec['af8']):<9} {_fh(rec['afc']):<9} "
                    f"{_fh(rec['c04']):<9} {_fh(rec['c08']):<10} {_fh(rec['c0c']):<9} {_fh(rec['c10']):<10}"
                )

    # ---- 5. HRAM word diff split (stable config-like vs state-dependent) ----
    hram_stable: list[tuple[int, int, int]] = []  # (addr, boot75, s==c1)
    hram_state_dep: list[tuple[int, int, int, int]] = []  # (addr, boot75, c1, s)
    hram_b75_eq_s_ne_c1: list[tuple[int, int, int]] = []  # (addr, boot75==s, c1)
    if c1_hram is not None and s_hram is not None:
        b75_hram = b75_bufs["hram"]
        for off in range(0, HRAM_LEN, 4):
            vb = u32(b75_hram, off)
            vc = u32(c1_hram, off)
            vs = u32(s_hram, off)
            addr = HRAM_BASE + off
            if vb != vs:
                if vc == vs:
                    hram_stable.append((addr, vb, vs))
                else:
                    hram_state_dep.append((addr, vb, vc, vs))
            elif vc != vs:
                hram_b75_eq_s_ne_c1.append((addr, vb, vc))

        if not quiet:
            print("\n=== 5. HRAM Word Diff (Boot 75 vs Android Scan-Only S, Split by C1 == S vs C1 != S) ===")
            print(f"  Boot75 != S & C1 == S (stable config-like): {len(hram_stable)} words")
            print(f"  Boot75 != S & C1 != S (state-dependent):    {len(hram_state_dep)} words")
            print(f"  Boot75 == S & C1 != S (connected-only):     {len(hram_b75_eq_s_ne_c1)} words")

            print("\n--- Focus Clusters (#16, #08, #15, #25..#29, #03, #14) ---")
            for cname, lo, hi in FOCUS_CLUSTERS:
                st_rows = [r for r in hram_stable if lo <= r[0] < hi]
                dy_rows = [r for r in hram_state_dep if lo <= r[0] < hi]
                eq_rows = [r for r in hram_b75_eq_s_ne_c1 if lo <= r[0] < hi]
                print(
                    f"\n  [{cname}] 0x{lo:08x}..0x{hi:08x}: "
                    f"stable(B75!=S==C1)={len(st_rows)}, state_dep(B75!=S!=C1)={len(dy_rows)}, conn_only(B75==S!=C1)={len(eq_rows)}"
                )
                print(f"    {'address':<12} {'boot75':<10} {'C1':<10} {'S':<10} class")
                shown = 0
                for off in range(lo - HRAM_BASE, hi - HRAM_BASE, 4):
                    vb = u32(b75_hram, off)
                    vc = u32(c1_hram, off)
                    vs = u32(s_hram, off)
                    if vb == vc == vs:
                        continue
                    if vb != vs and vc == vs:
                        tag = "STABLE(B75!=S==C1)"
                    elif vb != vs:
                        tag = "STATE(B75!=S,C1!=S)"
                    else:
                        tag = "CONN_ONLY(B75==S!=C1)"
                    if shown < 32:
                        print(f"    0x{HRAM_BASE + off:08x}   {vb:08x}   {vc:08x}   {vs:08x}   {tag}")
                    shown += 1
                if shown > 32:
                    print(f"    ... ({shown - 32} more words in cluster omitted)")

            print(f"\n--- Stable Config-Like HRAM Words (C1 == S != Boot 75, first 64 of {len(hram_stable)}) ---")
            print(f"{'address':<12} {'boot75':<12} {'android(C1=S)':<14}")
            for addr, vb, va in hram_stable[:64]:
                print(f"0x{addr:08x}   0x{vb:08x}   0x{va:08x}")
            if len(hram_stable) > 64:
                print(f"... ({len(hram_stable) - 64} more omitted; capped at 64)")

            print(f"\n--- State-Dependent HRAM Words (C1 != S and Boot 75 != S, first 64 of {len(hram_state_dep)}) ---")
            print(f"{'address':<12} {'boot75':<12} {'C1':<12} {'S':<12}")
            for addr, vb, vc, vs in hram_state_dep[:64]:
                print(f"0x{addr:08x}   0x{vb:08x}   0x{vc:08x}   0x{vs:08x}")
            if len(hram_state_dep) > 64:
                print(f"... ({len(hram_state_dep) - 64} more omitted; capped at 64)")

    return {
        "errors": errors,
        "ext_present": ext_present,
        "tp_verdict": tp_verdict,
        "rxhw_stable_diffs": rxhw_stable_diffs,
        "allow_summary": allow_summary,
        "region_diffs": region_diffs,
        "ctxt_rings_found": ctxt_rings_found,
        "ctxt_pause_state": ctxt_pause_state,
        "hram_stable": hram_stable,
        "hram_state_dep": hram_state_dep,
        "hram_b75_eq_s_ne_c1": hram_b75_eq_s_ne_c1,
    }


def run_selftest() -> int:
    consts = parse_rddm_constants()
    assert consts["kQ6RxRingCb"] == 0x01853748, consts
    assert consts["kQ6RxRingCbAt"] == 0x60, consts
    assert consts["kQ6RxRingBytes"] == 0x78, consts
    assert consts["kQ6RxRingArrayAt"] == 0x2C8, consts

    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        # Synthetic tp files: rx1.m0 (+0x18) advances in S, rx2.m0 (+0x38) constant in S
        for grp, cnt in (("c1", 3), ("s", 5), ("c2", 2)):
            for i in range(cnt):
                b = bytearray(TP_LEN)
                struct.pack_into("<I", b, 0x0C, 0x10 + i)
                struct.pack_into("<I", b, 0x18, 0x04 + i * 2)
                struct.pack_into("<I", b, 0x38, 0x100 if grp == "s" else 0x100 + i * 4)
                (d / f"{grp}_tp_{i}.bin").write_bytes(b)
        (d / "extval_idx0.bin").write_bytes(bytes(TP_LEN))
        (d / "extval_hram.bin").write_bytes(bytes(TP_LEN))

        # Synthetic rxhw / region / allow
        rxhw_a = bytearray(RXHW_LEN)
        struct.pack_into("<I", rxhw_a, (0x015189F8 - RXHW_BASE) + 0x20, 0x0147F30C)
        struct.pack_into("<I", rxhw_a, (0x015189F8 - RXHW_BASE) + 0x74, 0x00080000)
        for nm in ("c1_rxhw.bin", "s_rxhw.bin", "c2_rxhw.bin"):
            (d / nm).write_bytes(rxhw_a)
        reg = bytearray(REGION_LEN)
        struct.pack_into("<I", reg, 0x20, 0x0147F000)
        (d / "c1_region.bin").write_bytes(reg)
        allow = bytearray(ALLOW_LEN)
        struct.pack_into("<I", allow, 0x10, 1)
        struct.pack_into("<I", allow, 0x18, 0)
        (d / "c1_allow.bin").write_bytes(allow)

        # Synthetic rx_ctxt with MAC0 (0x01630240) and MAC1 (0x01631c38)
        ctxt = bytearray(CTXT_CHUNKS * CTXT_CHUNK_LEN)
        for ctx_a, ring_a, af4, c04, c0c in (
            (0x01630240, 0x01630508, 0, 0x34, 0x34),
            (0x01631C38, 0x01631F00, 4, 0x35, 0x34),
        ):
            ring_off = ring_a - CTXT_BASE
            struct.pack_into("<I", ctxt, ring_off + 0x00, ctx_a)
            struct.pack_into("<I", ctxt, ring_off + consts["kQ6RxRingCbAt"], consts["kQ6RxRingCb"])
            struct.pack_into("<I", ctxt, ring_off + consts["kQ6RxRingCbAt"] + 4, ring_a)
            struct.pack_into("<3I", ctxt, (ctx_a + 0xAF4) - CTXT_BASE, af4, 0, 3)
            struct.pack_into("<4I", ctxt, (ctx_a + 0xC04) - CTXT_BASE, c04, 0x1000, c0c, 0x1010)
        for prefix in ("c1_ctxt", "s_ctxt"):
            for i in range(CTXT_CHUNKS):
                (d / f"{prefix}_{i:02d}.bin").write_bytes(ctxt[i * CTXT_CHUNK_LEN : (i + 1) * CTXT_CHUNK_LEN])

        # Synthetic HRAM:
        # 0x0147f508: boot75=1, c1=2, s=2 (stable config-like)
        # 0x0147f58c: boot75=1, c1=3, s=2 (state-dependent)
        # 0x0147fca4: boot75=2, c1=3, s=2 (connected-only)
        h_c1 = bytearray(HRAM_LEN)
        h_s = bytearray(HRAM_LEN)
        struct.pack_into("<I", h_c1, 0x508, 2)
        struct.pack_into("<I", h_s, 0x508, 2)
        struct.pack_into("<I", h_c1, 0x58C, 3)
        struct.pack_into("<I", h_s, 0x58C, 2)
        struct.pack_into("<I", h_c1, 0xCA4, 3)
        struct.pack_into("<I", h_s, 0xCA4, 2)
        for i in range(HRAM_CHUNKS):
            (d / f"c1_hram_{i:02d}.bin").write_bytes(h_c1[i * HRAM_CHUNK_LEN : (i + 1) * HRAM_CHUNK_LEN])
            (d / f"s_hram_{i:02d}.bin").write_bytes(h_s[i * HRAM_CHUNK_LEN : (i + 1) * HRAM_CHUNK_LEN])

        # Synthetic Boot 75 log
        lines = [
            "100 PianoWifi: crash: q6dump hram @0147f500: 00000000 00000000 00000001 00000000 00000000 00000000 00000000 00000000",
            "101 PianoWifi: crash: q6dump hram @0147f580: 00000000 00000000 00000000 00000001 00000000 00000000 00000000 00000000",
            "102 PianoWifi: crash: q6dump hram @0147fca0: 00000000 00000002 00000000 00000000 00000000 00000000 00000000 00000000",
            "103 PianoWifi: crash: q6dump region @01561820: 0147f000 00000000 00000000 00000000 00000000 00000000 00000000 00000000",
            "104 PianoWifi: crash: q6dump allow @01533940: 00000000 00000000 00000000 00000000 00000001 00000000 00000000 00000000",
            "105 PianoWifi: crash: q6dump rxhw @01518a00: 00000000 00000000 00000000 00000000 00000000 00000000 0147f30c 00000000",
            "106 PianoWifi: crash: q6 rx ring @01630508 ctx 01630240 idx 0 [+00]: 01630240 00000000 0163050c 015189f8 01482910 00000000 00000020 00000000",
            "107 PianoWifi: crash: q6 rx_ctxt @01630240 [+ae0]: 00000000 015b9fd0 00000000 00000000 00000000 00000000 00000008 00000003",
            "108 PianoWifi: crash: q6 rx_ctxt @01631c38 [+ae0]: 00000000 015cfff8 00000000 00000000 00000000 00000000 00000000 00000002",
            "109 PianoWifi: crash: q6 rx_ctxt_tail @01630e00 [+040]: 00000000 00000000 00000000 00000000 00000000 00000020 00000009 00000000",
        ]
        log_path = d / "synth-b75.log"
        log_path.write_text("\n".join(lines) + "\n")

        res = analyze(d, log_path, quiet=True)
        assert not res["errors"], res["errors"]
        assert res["tp_verdict"]["rx1.m0"]["s"][2] is True
        assert res["tp_verdict"]["rx2.m0"]["s"][2] is False
        assert len(res["ctxt_rings_found"]["s"]) == 2
        assert res["ctxt_rings_found"]["s"][0][0] == 0x01630508
        ps = res["ctxt_pause_state"]
        assert ps[("b75", 0)]["af8"] == 8 and ps[("b75", 0)]["c04"] == 0
        assert ps[("b75", 1)]["afc"] == 2 and ps[("b75", 1)]["c04"] is None
        assert ps[("c1", 0)]["c04"] == 0x34 and ps[("c1", 1)]["af4"] == 4 and ps[("c1", 1)]["c04"] == 0x35
        assert res["hram_stable"] == [(0x0147F508, 1, 2)], res["hram_stable"]
        assert res["hram_state_dep"] == [(0x0147F58C, 1, 3, 2)], res["hram_state_dep"]
        assert res["hram_b75_eq_s_ne_c1"] == [(0x0147FCA4, 2, 3)], res["hram_b75_eq_s_ne_c1"]
        assert res["rxhw_stable_diffs"] == [("rx0.m0", 0x74, 0, 0x00080000)], res["rxhw_stable_diffs"]
        assert res["region_diffs"] == []

    print("wifi-athdiag-states selftest: all passed")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dir", type=Path, help="directory containing C1/S/C2 athdiag .bin samples")
    ap.add_argument("--boot75-log", type=Path, help="PianoWifi Boot 75 wifi.log containing q6dump lines")
    ap.add_argument("--check", action="store_true", help="exit non-zero if any required file is missing or wrong size")
    ap.add_argument("--selftest", action="store_true", help="run built-in synthetic self-test")
    args = ap.parse_args()

    if args.selftest:
        return run_selftest()
    if not args.dir or not args.boot75_log:
        ap.error("--dir and --boot75-log are required unless --selftest is given")

    res = analyze(args.dir, args.boot75_log, quiet=False)
    errors = res["errors"]
    if errors:
        print("\n=== Validation Errors ===", file=sys.stderr)
        for e in errors:
            print(" ", e, file=sys.stderr)
        if args.check:
            return 1
    elif args.check:
        ext_s = "with ext-path files" if res["ext_present"] else "idx-path only (ext optional)"
        print(f"\ncheck: OK (all required files present with expected sizes; {ext_s})")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
