#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cluster HRAM differences between macOS Boot 75 RDDM q6dump and Android athdiag snapshots."""

from __future__ import annotations

import argparse
import bisect
import collections
import importlib.util
import re
import struct
import tempfile
from pathlib import Path

HRAM_BASE = 0x0147F000
HRAM_LEN = 0xF000
GAP_SPLIT = 0x40
MAX_CLUSTERS = 40

IMAGE_CODE_RANGES: tuple[tuple[int, int], ...] = (
    (0x01362000, 0x01380000),  # seg5
    (0x01418000, 0x01423650),  # seg8
    (0x0146E000, 0x01470604),  # seg3
    (0x014AD000, 0x014FC204),  # seg9/10
    (0x01792000, 0x01A36000),  # seg14/16
)

ROM_RANGES: tuple[tuple[int, int], ...] = (
    (0x01200000, 0x01362000),
    (0x01C00000, 0x02000000),
)

PAGEABLE_RANGES: tuple[tuple[int, int], ...] = (
    (0x01B1C850, 0x01B9C850),
    (0x01B9C9E0, 0x01BB59E0),
)

VA_LINE_RE = re.compile(r"^\s*([0-9a-fA-F]+):")
PROLOGUE_RE = re.compile(r"\ballocframe\b|\bcall\s+0x12b5b[0-9a-fA-F]{2}\b")
CODE_REF_RE = re.compile(r"(?:##?0x|\b(?:call|jump)\s+0x)([0-9a-fA-F]{6,8})\b")


def load_compare_mod():
    p = Path(__file__).resolve().with_name("wifi-q6dump-compare.py")
    spec = importlib.util.spec_from_file_location("wifi_q6dump_compare", p)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def classify_word(v: int) -> str:
    if 0x0147F000 <= v < 0x0148E000:
        return "HRAM"
    if 0x0148E000 <= v < 0x014AD000:
        return "HCRAM"
    if 0x01500000 <= v < 0x0166D6A0:
        return "SRAM-data"
    for lo, hi in IMAGE_CODE_RANGES:
        if lo <= v < hi:
            return "image-code"
    for lo, hi in ROM_RANGES:
        if lo <= v < hi:
            return "ROM"
    for lo, hi in PAGEABLE_RANGES:
        if lo <= v < hi:
            return "PAGEABLE"
    if 0xE0000000 <= v < 0xE4000000:
        return "HWIO"
    if 0x98000000 <= v < 0xA0000000:
        return "host-DDR"
    return "small/other"


def u32(buf: bytes | bytearray, off: int) -> int:
    return struct.unpack_from("<I", buf, off)[0]


def build_clusters(
    hram_mac: bytes | bytearray, and_t0: bytes, and_post: bytes
) -> list[list[tuple[int, int, int, int, str]]]:
    diff_rows: list[tuple[int, int, int, int, str]] = []
    for off in range(0, HRAM_LEN, 4):
        vm = u32(hram_mac, off)
        vt = u32(and_t0, off)
        vp = u32(and_post, off)
        if vm == vt == vp:
            continue
        classes = []
        for val in (vm, vt, vp):
            c = classify_word(val)
            if c != "small/other" and c not in classes:
                classes.append(c)
        cls = "/".join(classes) if classes else "small/other"
        diff_rows.append((HRAM_BASE + off, vm, vt, vp, cls))

    clusters: list[list[tuple[int, int, int, int, str]]] = []
    cur: list[tuple[int, int, int, int, str]] = []
    for row in diff_rows:
        if cur and (row[0] - cur[-1][0] - 4) >= GAP_SPLIT:
            clusters.append(cur)
            cur = []
        cur.append(row)
    if cur:
        clusters.append(cur)
    return clusters


def guess_stride(cluster: list[tuple[int, int, int, int, str]]) -> int | None:
    by_cls: dict[str, list[int]] = collections.defaultdict(list)
    for addr, _, _, _, cls in cluster:
        if cls != "small/other":
            by_cls[cls].append(addr)
    deltas: collections.Counter[int] = collections.Counter()
    for addrs in by_cls.values():
        for a, b in zip(addrs, addrs[1:]):
            d = b - a
            if d > 0:
                deltas[d] += 1
    if not deltas:
        return None
    stride, count = deltas.most_common(1)[0]
    return stride if count >= 2 else None


def find_code_xrefs(
    cache_dir: Path, targets: set[int]
) -> dict[int, list[tuple[str, int, int | None, str]]]:
    results: dict[int, list[tuple[str, int, int | None, str]]] = {t: [] for t in targets}
    if not targets or not cache_dir.is_dir():
        return results
    remaining = set(targets)
    for asm_path in sorted(cache_dir.glob("seg*.asm")):
        if not remaining:
            break
        prologues: list[int] = []
        # Single-pass scan tracking nearest preceding heuristic prologue VA
        last_prologue: int | None = None
        last_va: int | None = None
        with asm_path.open("r", errors="replace") as f:
            for line in f:
                m_va = VA_LINE_RE.match(line)
                if m_va:
                    last_va = int(m_va.group(1), 16)
                    if PROLOGUE_RE.search(line):
                        last_prologue = last_va
                        prologues.append(last_va)
                for m_ref in CODE_REF_RE.finditer(line):
                    val = int(m_ref.group(1), 16)
                    if val in remaining and last_va is not None:
                        results[val].append((asm_path.name, last_va, last_prologue, " ".join(line.strip().split())[:100]))
                        if len(results[val]) >= 3:
                            remaining.discard(val)
    return results


def analyze(log_path: Path, android_dir: Path, cache_dir: Path, quiet: bool = False) -> dict[str, object]:
    cmp_mod = load_compare_mod()
    bufs, _, _ = cmp_mod.parse_q6dump(log_path)
    and_t0 = cmp_mod.load_android_hram(android_dir, "hram_t0")
    and_post = cmp_mod.load_android_hram(android_dir, "hram_post")
    hram_mac = bufs["hram"]

    clusters = build_clusters(hram_mac, and_t0, and_post)
    clusters_sorted = sorted(clusters, key=lambda c: (c[-1][0] - c[0][0] + 4, len(c)), reverse=True)
    shown = clusters_sorted[:MAX_CLUSTERS]

    code_vals: set[int] = set()
    for cl in shown:
        for _, vm, vt, vp, _ in cl:
            for v in (vm, vt, vp):
                if classify_word(v) in ("image-code", "ROM"):
                    code_vals.add(v)
    xrefs = find_code_xrefs(cache_dir, code_vals)

    if not quiet:
        print(
            f"=== HRAM Diff Clusters: {len(clusters)} total (showing top {len(shown)} by span, gap split >= 0x{GAP_SPLIT:x}) ==="
        )
        for ci, cl in enumerate(shown, 1):
            lo, hi = cl[0][0], cl[-1][0] + 4
            span = hi - lo
            stride = guess_stride(cl)
            s_str = f"0x{stride:x}" if stride is not None else "n/a"
            static_n = sum(1 for _, vm, vt, vp, _ in cl if vt == vp and vm != vt)
            dyn_n = len(cl) - static_n
            print(
                f"\n--- Cluster #{ci:02d}: 0x{lo:08x}..0x{hi:08x} (span=0x{span:x}, words={len(cl)}, "
                f"static={static_n}, dynamic={dyn_n}, stride_guess={s_str}) ---"
            )
            print(f"{'address':<12} {'macOS':<12} {'Android_t0':<12} {'Android_post':<12} class")
            for addr, vm, vt, vp, cls in cl:
                print(f"0x{addr:08x}   0x{vm:08x}   0x{vt:08x}   0x{vp:08x}   {cls}")
            cl_code = sorted(
                {
                    v
                    for _, vm, vt, vp, _ in cl
                    for v in (vm, vt, vp)
                    if classify_word(v) in ("image-code", "ROM")
                }
            )
            if cl_code:
                print("  [heuristic containing-function xrefs for image-code/ROM values]")
                for v in cl_code:
                    sites = xrefs.get(v, [])
                    if not sites:
                        print(f"    0x{v:08x} ({classify_word(v)}): no literal/call/jump xref in asm cache")
                    else:
                        for fname, va, fn_va, text in sites:
                            fn_s = f"~0x{fn_va:08x}" if fn_va is not None else "unknown"
                            print(f"    0x{v:08x} ({classify_word(v)}): {fname} @0x{va:08x} (fn {fn_s}): {text}")

    return {
        "total_clusters": len(clusters),
        "shown_clusters": shown,
        "xrefs": xrefs,
    }


def run_selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        and_t0 = bytearray(HRAM_LEN)
        and_post = bytearray(HRAM_LEN)
        # Cluster A: stride 0x2c ROM pointers (0x01276b6c) at 0x0148035c, 0x388, 0x3b4
        for off in (0x135C, 0x1388, 0x13B4):
            struct.pack_into("<I", and_t0, off, 0x01276B6C)
            struct.pack_into("<I", and_post, off, 0x01276B6C)
        # Cluster B: separated by > 0x40 gap, small flag at 0x0147f508
        struct.pack_into("<I", and_t0, 0x508, 0x01070401)
        struct.pack_into("<I", and_post, 0x508, 0x01070401)
        for i in range(10):
            (d / f"hram_t0_{i:02d}.bin").write_bytes(and_t0[i * 0x1800 : (i + 1) * 0x1800])
            (d / f"hram_post_{i:02d}.bin").write_bytes(and_post[i * 0x1800 : (i + 1) * 0x1800])

        log_path = d / "synth-wifi.log"
        log_path.write_text(
            "100 PianoWifi: crash: q6dump hram @0147f500: "
            "00000000 00000000 01000401 00000000 00000000 00000000 00000000 00000000\n"
        )
        cache = d / "cache"
        cache.mkdir()
        (cache / "seg5_01362000.asm").write_text(
            " 137ec80:\t00 00 00 00\t00000000 { allocframe(#0x10) }\n"
            " 137eca0:\t80 e5 05 73\t7305e580 { r1:0 = combine(r5,##0x1276b6c) }\n"
        )
        res = analyze(log_path, d, cache, quiet=True)
        assert res["total_clusters"] == 2, res["total_clusters"]
        shown = res["shown_clusters"]
        assert guess_stride(shown[0]) == 0x2C, guess_stride(shown[0])
        assert 0x01276B6C in res["xrefs"] and res["xrefs"][0x01276B6C][0][1] == 0x0137ECA0
        assert res["xrefs"][0x01276B6C][0][2] == 0x0137EC80
    print("wifi-hram-objects selftest: all passed")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--log", type=Path, help="PianoWifi wifi.log with q6dump lines")
    ap.add_argument("--android", type=Path, help="Android athdiag sample directory")
    ap.add_argument("--cache", type=Path, help="directory containing seg*.asm disassemblies")
    ap.add_argument("--selftest", action="store_true", help="run built-in self-test")
    args = ap.parse_args()
    if args.selftest:
        return run_selftest()
    if not args.log or not args.android or not args.cache:
        ap.error("--log, --android, and --cache are required unless --selftest is given")
    analyze(args.log, args.android, args.cache)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
