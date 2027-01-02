#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare PianoWifi RDDM q6dump ranges against Android stock athdiag HRAM snapshots."""

from __future__ import annotations

import argparse
import importlib.util
import re
import struct
import sys
import tempfile
from pathlib import Path

RANGES: dict[str, tuple[int, int]] = {
    "hram": (0x0147F000, 0xF000),
    "rxhw": (0x015189E0, 0x0E60),
    "region": (0x01561800, 0x0600),
    "allow": (0x01533940, 0x0100),
}

ROW_RE = re.compile(
    r"crash:\s+q6dump\s+(hram|rxhw|region|allow)\s+@([0-9a-fA-F]{8}):\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+"
    r"([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})\s+([0-9a-fA-F]{8})"
)
SUM_RE = re.compile(
    r"crash:\s+q6dump\s+(hram|rxhw|region|allow):\s+(\d+)\s+rows,\s+(\d+)\s+zero rows skipped,\s+dropped\s+(\d+)"
)


def load_static_regions() -> dict[int, tuple[str, int | None, int | None]]:
    dec_path = Path(__file__).resolve().with_name("wifi-athdiag-decode.py")
    spec = importlib.util.spec_from_file_location("wifi_athdiag_decode", dec_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return {idx: (name, base, size) for idx, name, base, size, _ in mod.REGION_TABLE}


def parse_q6dump(log_path: Path) -> tuple[dict[str, bytearray], dict[str, int], dict[str, tuple[int, int, int]]]:
    bufs = {tag: bytearray(size) for tag, (_, size) in RANGES.items()}
    row_counts = {tag: 0 for tag in RANGES}
    summaries: dict[str, tuple[int, int, int]] = {}
    for line in log_path.read_text(errors="replace").splitlines():
        m = ROW_RE.search(line)
        if m:
            tag = m.group(1)
            addr = int(m.group(2), 16)
            base, size = RANGES[tag]
            if base <= addr and addr + 32 <= base + size and (addr - base) % 4 == 0:
                words = [int(m.group(i), 16) for i in range(3, 11)]
                struct.pack_into("<8I", bufs[tag], addr - base, *words)
                row_counts[tag] += 1
            continue
        sm = SUM_RE.search(line)
        if sm:
            summaries[sm.group(1)] = (int(sm.group(2)), int(sm.group(3)), int(sm.group(4)))
    return bufs, row_counts, summaries


def load_android_hram(android_dir: Path, prefix: str) -> bytes:
    parts: list[bytes] = []
    for i in range(10):
        p = android_dir / f"{prefix}_{i:02d}.bin"
        data = p.read_bytes()
        if len(data) != 0x1800:
            raise ValueError(f"{p}: expected 0x1800 bytes, got {len(data)}")
        parts.append(data)
    return b"".join(parts)


def u32(buf: bytes | bytearray, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def compare_and_report(
    log_path: Path, android_dir: Path, quiet: bool = False, full_rings: bool = False
) -> dict[str, object]:
    bufs, row_counts, summaries = parse_q6dump(log_path)
    and_t0 = load_android_hram(android_dir, "hram_t0")
    and_post = load_android_hram(android_dir, "hram_post")
    static_regions = load_static_regions()

    hram_mac = bufs["hram"]
    hram_base, hram_len = RANGES["hram"]

    # Static mismatches: Android t0 == post, macOS differs
    static_mismatches: list[tuple[int, int, int]] = []
    for off in range(0, hram_len, 4):
        vt0 = u32(and_t0, off)
        vpost = u32(and_post, off)
        vmac = u32(hram_mac, off)
        if vt0 == vpost and vmac != vt0:
            static_mismatches.append((hram_base + off, vmac, vt0))

    # Decode rxhw: rx_ring idx0..4 x mac0..1 at 0x015189f8, dst_ring idx0..4 x mac0..1 at 0x01519250
    rxhw_base, rxhw_len = RANGES["rxhw"]
    rxhw_buf = bufs["rxhw"]
    rx_entries: list[tuple[str, int, dict[int, int]]] = []
    full_ring_words: list[tuple[str, int, list[int]]] = []
    for kind, tbl_base in (("rx", 0x015189F8), ("dst", 0x01519250)):
        for idx in range(5):
            for mac in range(2):
                addr = tbl_base + idx * 0x130 + mac * 0x98
                rel = addr - rxhw_base
                if rel < 0 or rel + 0x98 > rxhw_len:
                    continue
                words38 = list(struct.unpack_from("<38I", rxhw_buf, rel))
                full_ring_words.append((f"{kind}{idx}.m{mac}", addr, words38))
                cols = {
                    off: words38[off // 4]
                    for off in (0x20, 0x34, 0x38, 0x3C, 0x40, 0x70, 0x74, 0x90, 0x94)
                }
                rx_entries.append((f"{kind}{idx}.m{mac}", addr, cols))

    # Decode region table at 0x01561820 (37 entries, stride 0x28)
    reg_base, _ = RANGES["region"]
    reg_buf = bufs["region"]
    region_rows: list[tuple[int, int, int, int, str]] = []
    region_mismatches: list[str] = []
    for idx in range(0x25):
        rel = (0x01561820 - reg_base) + idx * 0x28
        base = u32(reg_buf, rel + 0x00)
        size = u32(reg_buf, rel + 0x10)
        name_ptr = u32(reg_buf, rel + 0x24)
        exp = static_regions.get(idx)
        status = "-"
        if exp:
            ename, ebase, esize = exp
            ok_b = ebase is None or base == ebase
            ok_s = esize is None or size == esize
            if ok_b and ok_s:
                status = f"MATCH ({ename})"
            else:
                status = f"DIFF ({ename}: exp base={hex(ebase) if ebase is not None else 'any'} size={esize if esize is None else hex(esize)})"
                region_mismatches.append(f"idx=0x{idx:02x} {status} got base={base:#x} size={size:#x}")
        region_rows.append((idx, base, size, name_ptr, status))

    # Decode allowlist at 0x01533950 (init flag +0, enable +8, 16 entries at +0x28/+0x2c/+0x30 stride 0xc)
    allow_base, _ = RANGES["allow"]
    allow_buf = bufs["allow"]
    allow_init = u32(allow_buf, 0x01533950 - allow_base)
    allow_en = u32(allow_buf, 0x01533958 - allow_base)
    allow_entries: list[tuple[int, int, int, int]] = []
    for i in range(16):
        rel = (0x01533950 - allow_base) + 0x28 + i * 0x0C
        fl, st, en = struct.unpack_from("<3I", allow_buf, rel)
        if fl or st or en:
            allow_entries.append((i, fl, st, en))

    if not quiet:
        print("=== q6dump Parse Summary ===")
        for tag in ("hram", "rxhw", "region", "allow"):
            s = summaries.get(tag)
            s_str = f"reported={s[0]} skipped={s[1]} dropped={s[2]}" if s else "no summary line"
            print(f"  {tag:<8} parsed_rows={row_counts[tag]:<5} ({s_str})")

        print("\n=== HRAM Ring Pointer Area (0x0147f2c0..0x0147f340): macOS vs Android t0/post ===")
        print(f"{'address':<12} {'macOS':<12} {'Android_t0':<12} {'Android_post':<12} note")
        for addr in range(0x0147F2C0, 0x0147F340, 4):
            off = addr - hram_base
            vm, vt, vp = u32(hram_mac, off), u32(and_t0, off), u32(and_post, off)
            note = {
                0x0147F30C: "rx0_tp",
                0x0147F318: "rx1_tp",
                0x0147F31C: "rx3_tp",
            }.get(addr, "")
            if vm or vt or vp or note:
                print(f"0x{addr:08x}   0x{vm:08x}   0x{vt:08x}   0x{vp:08x}   {note}")

        print(f"\n=== HRAM Static Mismatches (Android t0 == post != macOS): {len(static_mismatches)} total ===")
        print(f"{'address':<12} {'macOS':<12} {'Android_const':<14}")
        for addr, vm, va in static_mismatches[:128]:
            print(f"0x{addr:08x}   0x{vm:08x}   0x{va:08x}")
        if len(static_mismatches) > 128:
            print(f"... ({len(static_mismatches) - 128} more static mismatches omitted; capped at 128 rows)")

        print("\n=== Q6 rx_ring / dst_ring .hw Tables (0x015189f8 / 0x01519250) ===")
        print(
            f"{'ring':<8} {'addr':<10} {'+20(tp)':<10} {'+34':<5} {'+38':<5} "
            f"{'+3c':<10} {'+40':<6} {'+70':<10} {'+74':<10} {'+90':<5} {'+94':<5}"
        )
        for label, addr, c in rx_entries:
            if any(c.values()):
                print(
                    f"{label:<8} {addr:08x}   {c[0x20]:08x}   {c[0x34]:<5x} {c[0x38]:<5x} "
                    f"{c[0x3C]:08x}   {c[0x40]:<6x} {c[0x70]:08x}   {c[0x74]:08x}   {c[0x90]:<5x} {c[0x94]:<5x}"
                )

        if full_rings:
            print("\n=== Full 38-Word rx_ring / dst_ring .hw Dump ===")
            for label, addr, words38 in full_ring_words:
                if not any(words38):
                    print(f"{label:<8} @{addr:08x}: (all zero)")
                    continue
                for row in range(0, 38, 8):
                    chunk = words38[row : row + 8]
                    wstr = " ".join(f"{w:08x}" for w in chunk)
                    print(f"{label:<8} @{addr:08x} [+{row * 4:02x}]: {wstr}")

        print("\n=== Q6 athdiag Region Table (0x01561820, 37 entries) vs Static Table ===")
        print(f"{'idx':<5} {'base':<11} {'size':<11} {'name_ptr':<11} comparison")
        for idx, base, size, nptr, status in region_rows:
            if base or size or nptr or status != "-":
                print(f"0x{idx:02x}  0x{base:08x}  0x{size:08x}  0x{nptr:08x}  {status}")

        print(f"\n=== Q6 athdiag Allowlist (0x01533950: init={allow_init}, enable={allow_en}) ===")
        if allow_entries:
            for i, fl, st, en in allow_entries:
                print(f"  [{i:2d}] flags=0x{fl:08x} start=0x{st:08x} end=0x{en:08x}")
        else:
            print("  (all 16 entries zero)")

    return {
        "row_counts": row_counts,
        "summaries": summaries,
        "static_mismatches": static_mismatches,
        "rx_entries": rx_entries,
        "full_ring_words": full_ring_words,
        "region_mismatches": region_mismatches,
        "allow_entries": allow_entries,
    }


def run_selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        # Build synthetic Android HRAM t0 and post (10 chunks x 0x1800)
        hram_t0 = bytearray(0xF000)
        hram_post = bytearray(0xF000)
        # Constant Android word at 0x0147f2e0 (mismatch with macOS)
        struct.pack_into("<I", hram_t0, 0x2E0, 0x12345678)
        struct.pack_into("<I", hram_post, 0x2E0, 0x12345678)
        # Changing Android word at 0x0147f318 (not a static mismatch)
        struct.pack_into("<I", hram_t0, 0x318, 0x00000010)
        struct.pack_into("<I", hram_post, 0x318, 0x00000020)
        for i in range(10):
            (d / f"hram_t0_{i:02d}.bin").write_bytes(hram_t0[i * 0x1800 : (i + 1) * 0x1800])
            (d / f"hram_post_{i:02d}.bin").write_bytes(hram_post[i * 0x1800 : (i + 1) * 0x1800])

        # Build synthetic log with hram, rxhw, region, allow rows
        lines: list[str] = []
        # hram row @ 0x0147f2e0: word0 differs from Android (0xdeadbeef != 0x12345678)
        lines.append(
            "1000 PianoWifi: crash: q6dump hram @0147f2e0: deadbeef 00000000 00000000 00000000 "
            "00000000 00000000 00000000 00000000 [+10 ms]"
        )
        lines.append("1001 PianoWifi: crash: q6dump hram: 1 rows, 1919 zero rows skipped, dropped 0")
        # rxhw: populate rx0 (0x015189f8) +0x20 = 0x0147f30c, +0x74 = 0x00040000
        rxhw = bytearray(0xE60)
        struct.pack_into("<I", rxhw, (0x015189F8 - 0x015189E0) + 0x20, 0x0147F30C)
        struct.pack_into("<I", rxhw, (0x015189F8 - 0x015189E0) + 0x74, 0x00040000)
        for off in range(0, len(rxhw), 32):
            w = struct.unpack_from("<8I", rxhw, off)
            lines.append(
                f"1100 PianoWifi: crash: q6dump rxhw @{0x015189e0 + off:08x}: "
                + " ".join(f"{x:08x}" for x in w)
            )
        lines.append("1200 PianoWifi: crash: q6dump rxhw: 115 rows, 0 zero rows skipped, dropped 0")
        # region: populate idx 0 (HRAM 0x0147f000/0xf000) and idx 1 (HCRAM 0x0148e000/0x1f000)
        reg = bytearray(0x600)
        struct.pack_into("<I", reg, 0x20 + 0 * 0x28 + 0x00, 0x0147F000)
        struct.pack_into("<I", reg, 0x20 + 0 * 0x28 + 0x10, 0x0000F000)
        struct.pack_into("<I", reg, 0x20 + 1 * 0x28 + 0x00, 0x0148E000)
        struct.pack_into("<I", reg, 0x20 + 1 * 0x28 + 0x10, 0x0001F000)
        for off in range(0, len(reg), 32):
            w = struct.unpack_from("<8I", reg, off)
            lines.append(
                f"1300 PianoWifi: crash: q6dump region @{0x01561800 + off:08x}: "
                + " ".join(f"{x:08x}" for x in w)
            )
        lines.append("1350 PianoWifi: crash: q6dump region: 48 rows, 0 zero rows skipped, dropped 0")
        # allow: init=1, en=1, entry 0 = (3, 0x0147f000, 0x0148e000)
        allow = bytearray(0x100)
        struct.pack_into("<I", allow, 0x10, 1)
        struct.pack_into("<I", allow, 0x18, 1)
        struct.pack_into("<3I", allow, 0x10 + 0x28, 3, 0x0147F000, 0x0148E000)
        for off in range(0, len(allow), 32):
            w = struct.unpack_from("<8I", allow, off)
            lines.append(
                f"1400 PianoWifi: crash: q6dump allow @{0x01533940 + off:08x}: "
                + " ".join(f"{x:08x}" for x in w)
            )
        lines.append("1410 PianoWifi: crash: q6dump allow: 8 rows, 0 zero rows skipped, dropped 0")

        log_path = d / "synth-wifi.log"
        log_path.write_text("\n".join(lines) + "\n")
        res = compare_and_report(log_path, d, quiet=True, full_rings=True)
        assert res["row_counts"] == {"hram": 1, "rxhw": 115, "region": 48, "allow": 8}, res["row_counts"]
        assert res["summaries"]["hram"] == (1, 1919, 0)
        assert res["static_mismatches"] == [(0x0147F2E0, 0xDEADBEEF, 0x12345678)], res["static_mismatches"]
        rx0 = dict((lbl, c) for lbl, _, c in res["rx_entries"])["rx0.m0"]
        assert rx0[0x20] == 0x0147F30C and rx0[0x74] == 0x00040000
        full_map = {lbl: words for lbl, _, words in res["full_ring_words"]}
        assert len(full_map) == 20 and len(full_map["rx0.m0"]) == 38
        assert full_map["rx0.m0"][0x20 // 4] == 0x0147F30C and full_map["rx0.m0"][0x74 // 4] == 0x00040000
        assert res["allow_entries"] == [(0, 3, 0x0147F000, 0x0148E000)]
    print("wifi-q6dump-compare selftest: all passed")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--log", type=Path, help="PianoWifi wifi.log containing crash: q6dump lines")
    ap.add_argument("--android", type=Path, help="directory containing Android hram_t0_NN.bin / hram_post_NN.bin")
    ap.add_argument("--selftest", action="store_true", help="run built-in synthetic self-test")
    ap.add_argument("--full-rings", action="store_true", help="print all 38 words of every rx_ring and dst_ring entry")
    args = ap.parse_args()
    if args.selftest:
        return run_selftest()
    if not args.log or not args.android:
        ap.error("--log and --android are required unless --selftest is given")
    compare_and_report(args.log, args.android, full_rings=args.full_rings)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
