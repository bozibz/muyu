#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline Hexagon disassembly xref tool for Q6 msg #0x41 (rx pause/resume), rx_ctxt +0xaf8/+0xafc/+0xb40, and HRAM clusters."""

from __future__ import annotations

import argparse
import collections
import re
import sys
import tempfile
from pathlib import Path

VA_LINE_RE = re.compile(r"^\s*([0-9a-fA-F]+):")
PROLOGUE_RE = re.compile(r"\ballocframe\b|\bcall\s+0x12b5b[0-9a-fA-F]{2}\b")
CALL_JUMP_RE = re.compile(r"\b(?:call|jump)\s+0x([0-9a-fA-F]+)\b")
COMBINE_R1_RE = re.compile(r"r1:0\s*=\s*combine\(##?(0x[0-9a-fA-F]+),")
MOV_R1_RE = re.compile(r"\br1\s*=\s*##?(0x[0-9a-fA-F]+)\b")

HANDLER_VA = 0x0184FD2C
HANDLER_END = 0x0184FEA8
REG_VA = 0x018C599C
MSG_ID = 0x41

REQUIRED_HANDLER_TOKENS: tuple[str, ...] = (
    "#0xc04",
    "#0xc08",
    "#0xc0c",
    "#0xc10",
    "#0xaf4",
    "#0xaf8",
    "call 0x1c01d2c",
    "#0x3b8",
    "call 0x12780f0",
)

HRAM_CLUSTERS: tuple[tuple[str, int, int], ...] = (
    ("#27 word_f000", 0x0147F000, 0x0147F004),
    ("#25 flag_f504_f50c", 0x0147F504, 0x0147F510),
    ("#28 flag_f58c", 0x0147F58C, 0x0147F590),
    ("#08 unknown_fdc0_fef4", 0x0147FDC0, 0x0147FEF4),
)

LIT_ADDR_RE = re.compile(r"##0x0?([0-9a-fA-F]{6,8})\b")


def load_asm_cache(cache_dir: Path) -> dict[str, list[str]]:
    files = sorted(cache_dir.glob("seg*.asm"))
    if not files:
        raise FileNotFoundError(f"no seg*.asm files found in {cache_dir}")
    return {p.name: p.read_text(errors="replace").splitlines() for p in files}


def line_va(line: str) -> int | None:
    m = VA_LINE_RE.match(line)
    return int(m.group(1), 16) if m else None


def find_enclosing_fn(lines: list[str], idx: int, max_back: int = 400) -> int | None:
    for j in range(idx, max(-1, idx - max_back), -1):
        if PROLOGUE_RE.search(lines[j]):
            va = line_va(lines[j])
            if va is not None:
                # If allocframe is immediately preceded by call 0x12b5bxx (save stub), use that entry VA.
                if j > 0 and "allocframe" in lines[j] and re.search(r"\bcall\s+0x12b5b[0-9a-fA-F]{2}\b", lines[j - 1]):
                    prev_va = line_va(lines[j - 1])
                    if prev_va is not None:
                        return prev_va
                return va
    return None


def extract_r1_imm(ctx_lines: list[str]) -> str | None:
    text = "\n".join(ctx_lines)
    m = COMBINE_R1_RE.search(text)
    if m:
        return m.group(1).lower()
    m = MOV_R1_RE.search(text)
    if m:
        return m.group(1).lower()
    return None


def find_refs_to_va(asms: dict[str, list[str]], target_va: int) -> list[tuple[str, int, int | None, str]]:
    hx = f"{target_va:x}"
    pat = re.compile(rf"(?:call|jump|##)0x0?{hx}\b", re.I)
    out: list[tuple[str, int, int | None, str]] = []
    for fname, lines in asms.items():
        for i, ln in enumerate(lines):
            if pat.search(ln):
                va = line_va(ln)
                if va is None:
                    continue
                fn = find_enclosing_fn(lines, i)
                out.append((fname, va, fn, " ".join(ln.strip().split())[:100]))
    return out


def analyze(cache_dir: Path, quiet: bool = False) -> dict[str, object]:
    asms = load_asm_cache(cache_dir)

    # (a) Check #0x41 <-> 0x184fd2c registration at 0x18c599c
    reg_hits: list[tuple[str, int, str]] = []
    # (b) Check 0x184fd2c..0x184fea8 handler structure
    handler_lines: list[str] = []
    # (c) Scan 0x127ac5c and 0x127a9c0 calls + #0x41 posters
    ac5c_dist: collections.Counter[str] = collections.Counter()
    a9c0_dist: collections.Counter[str] = collections.Counter()
    posters_ac5c: list[tuple[str, int, int | None, list[str]]] = []
    posters_a9c0: list[tuple[str, int, int | None, list[str]]] = []
    other_41_calls: list[tuple[str, int, int | None, str, list[str]]] = []
    # (d) +0xaf8, +0xafc, 0x17b8dfc timer sites
    af8_sites: list[tuple[str, int, int | None, str, str]] = []
    timer_17b8dfc_sites: list[tuple[str, int, int | None, list[str]]] = []
    # (e) HRAM cluster literal xrefs
    hram_refs: dict[str, list[tuple[str, int, int | None, int, str]]] = {name: [] for name, _, _ in HRAM_CLUSTERS}

    for fname, lines in asms.items():
        for i, ln in enumerate(lines):
            va = line_va(ln)
            if va is not None:
                if va == REG_VA and "0x184fd2c" in ln and "#0x41" in ln:
                    nxt = lines[i + 1] if i + 1 < len(lines) else ""
                    reg_hits.append((fname, va, f"{ln.strip()} | {nxt.strip()}"))
                if HANDLER_VA <= va < HANDLER_END:
                    handler_lines.append(ln)

            if "call 0x127ac5c" in ln or "jump 0x127ac5c" in ln:
                ctx = lines[max(0, i - 6) : min(len(lines), i + 5)]
                r1 = extract_r1_imm(ctx) or "non-imm"
                ac5c_dist[r1] += 1
                if r1 == "0x41" or re.search(r"#0x41\b", "\n".join(ctx)):
                    if va is not None:
                        posters_ac5c.append((fname, va, find_enclosing_fn(lines, i), ctx))

            if "call 0x127a9c0" in ln or "jump 0x127a9c0" in ln:
                ctx = lines[max(0, i - 8) : min(len(lines), i + 5)]
                r1 = extract_r1_imm(ctx) or "non-imm"
                a9c0_dist[r1] += 1
                if r1 == "0x41" or re.search(r"#0x41\b", "\n".join(ctx)):
                    if va is not None:
                        posters_a9c0.append((fname, va, find_enclosing_fn(lines, i), ctx))

            if "#0x41" in ln and va != REG_VA:
                if re.search(r"\br1\s*=\s*#0x41\b|r1:0\s*=\s*combine\(#0x41,", ln):
                    win = lines[max(0, i - 2) : min(len(lines), i + 5)]
                    win_s = "\n".join(win)
                    if "0x18c5a58" not in win_s and "0x18c5a50" not in win_s and "0x127ac5c" not in win_s and "0x127a9c0" not in win_s:
                        calls = CALL_JUMP_RE.findall(win_s)
                        if calls and va is not None:
                            other_41_calls.append((fname, va, find_enclosing_fn(lines, i), " ".join(ln.strip().split()), [f"0x{c}" for c in calls]))

            if "#0xaf8" in ln and va is not None:
                fwd = "\n".join(lines[i : min(len(lines), i + 5)])
                note = "read"
                if "memd(" in ln and "=" in ln:
                    note = "memd write (non-rx_ctxt struct)"
                elif re.search(r"memw\([^)]*#0xaf8\)\s*=", ln):
                    note = "init/store word"
                elif "setbit(#0x0)" in fwd:
                    note = "setbit(0)"
                elif "setbit(#0x1)" in fwd:
                    note = "setbit(1)"
                elif "clrbit(#0x0)" in fwd:
                    note = "clrbit(0)"
                elif "clrbit(#0x1)" in fwd:
                    note = "clrbit(1)"
                elif "setbit(#0x3)" in fwd or "clrbit(#0x3)" in fwd:
                    note = "bit3 op!"
                af8_sites.append((fname, va, find_enclosing_fn(lines, i), note, " ".join(ln.strip().split())[:90]))

            if "0x17b8dfc" in ln and va is not None:
                ctx = lines[max(0, i - 6) : min(len(lines), i + 20)]
                timer_17b8dfc_sites.append((fname, va, find_enclosing_fn(lines, i), ctx))

            for m_lit in LIT_ADDR_RE.finditer(ln):
                val = int(m_lit.group(1), 16)
                for cname, lo, hi in HRAM_CLUSTERS:
                    if lo <= val < hi and va is not None:
                        hram_refs[cname].append((fname, va, find_enclosing_fn(lines, i), val, " ".join(ln.strip().split())[:95]))

    handler_text = "\n".join(handler_lines)
    handler_tokens = {tok: (tok in handler_text) for tok in REQUIRED_HANDLER_TOKENS}

    # Backtrack all #0x41 posters up to 3 levels
    poster_chains: list[tuple[int, int, list[tuple[int, int, str, int, int | None, str]]]] = []
    for _, pva, pfn, _ in posters_ac5c + posters_a9c0:
        if pfn is None:
            continue
        chain: list[tuple[int, int, str, int, int | None, str]] = []
        seen = {pfn, pfn + 4}
        frontier = [(0, pfn), (0, pfn + 4)]
        while frontier:
            depth, tgt = frontier.pop(0)
            if depth >= 3:
                continue
            for r_fname, r_va, r_fn, r_txt in find_refs_to_va(asms, tgt):
                chain.append((depth + 1, tgt, r_fname, r_va, r_fn, r_txt))
                if r_fn is not None:
                    for cand in (r_fn, r_fn + 4):
                        if cand not in seen:
                            seen.add(cand)
                            frontier.append((depth + 1, cand))
        poster_chains.append((pva, pfn, chain))

    af8_bit3_ram_writers = [s for s in af8_sites if "bit3" in s[3]]

    if not quiet:
        print("=== (a) Thread Message #0x41 Registration (0x18c599c) ===")
        for fnm, va, txt in reg_hits:
            print(f"  {fnm} @0x{va:08x}: {txt}")
        if not reg_hits:
            print("  NOT FOUND")

        print(f"\n=== (b) Handler 0x{HANDLER_VA:08x}..0x{HANDLER_END:08x} Pause/Resume Structure ===")
        print(f"  lines in range: {len(handler_lines)}")
        for tok, ok in handler_tokens.items():
            print(f"  token {tok:<16}: {'OK' if ok else 'MISSING'}")

        print("\n=== (c) Thread Message #0x41 Posting Sites ===")
        print(f"  0x127ac5c (alloc-buffer msg) total={sum(ac5c_dist.values())}, top r1={ac5c_dist.most_common(10)}")
        print(f"  0x127ac5c #0x41 hits: {len(posters_ac5c)}")
        for fnm, va, fn, _ in posters_ac5c:
            print(f"    {fnm} @0x{va:08x} (fn {hex(fn) if fn else 'unknown'})")
        print(f"  0x127a9c0 (inline-payload msg) total={sum(a9c0_dist.values())}, top r1={a9c0_dist.most_common(10)}")
        print(f"  0x127a9c0 #0x41 hits: {len(posters_a9c0)}")
        for fnm, va, fn, ctx in posters_a9c0:
            print(f"    {fnm} @0x{va:08x} (fn {hex(fn) if fn else 'unknown'}):")
            for cl in ctx:
                print(f"      {cl[:105]}")
        print(f"  Other r1=#0x41 near non-registration calls: {len(other_41_calls)}")
        for fnm, va, fn, txt, calls in other_41_calls[:10]:
            print(f"    {fnm} @0x{va:08x} (fn {hex(fn) if fn else 'unknown'}): {txt} -> {calls}")

        print("\n  --- Caller Backtrack (up to 3 levels) ---")
        for pva, pfn, chain in poster_chains:
            print(f"  Poster @0x{pva:08x} in fn 0x{pfn:08x}:")
            for depth, tgt, r_fname, r_va, r_fn, r_txt in chain:
                print(f"    L{depth} -> 0x{tgt:08x}: {r_fname} @0x{r_va:08x} (fn {hex(r_fn) if r_fn else 'unknown'}): {r_txt}")

        print("\n=== (d) rx_ctxt +0xaf8 / +0xafc / +0xb40 (cb 0x017b8dfc) Read/Write Sites ===")
        print(f"  +0xaf8 sites ({len(af8_sites)}), RAM bit3 writers={len(af8_bit3_ram_writers)}:")
        for fnm, va, fn, note, txt in af8_sites:
            print(f"    {fnm} @0x{va:08x} (fn {hex(fn) if fn else 'unknown'}): [{note:<28}] {txt}")
        print(f"\n  0x017b8dfc timer sites ({len(timer_17b8dfc_sites)}):")
        for fnm, va, fn, ctx in timer_17b8dfc_sites:
            print(f"    {fnm} @0x{va:08x} (fn {hex(fn) if fn else 'unknown'}):")
            for cl in ctx:
                if any(k in cl for k in ("#0xafc", "#0xb40", "17b8dfc", "1277e50", "127805c", "cmp.eq", "setbit", "0xf4240")):
                    print(f"      {cl[:105]}")

        print("\n=== (e) HRAM Stable Cluster Literal Xrefs ===")
        for cname, lo, hi in HRAM_CLUSTERS:
            hits = hram_refs[cname]
            if not hits:
                print(f"  {cname} (0x{lo:08x}..0x{hi:08x}): no literal xref")
            else:
                print(f"  {cname} (0x{lo:08x}..0x{hi:08x}): {len(hits)} hit(s)")
                for fnm, va, fn, val, txt in hits:
                    print(f"    {fnm} @0x{va:08x} (fn {hex(fn) if fn else 'unknown'}) val=0x{val:08x}: {txt}")

    return {
        "reg_hits": reg_hits,
        "handler_tokens": handler_tokens,
        "posters_ac5c": posters_ac5c,
        "posters_a9c0": posters_a9c0,
        "poster_chains": poster_chains,
        "af8_sites": af8_sites,
        "af8_bit3_ram_writers": af8_bit3_ram_writers,
        "timer_17b8dfc_sites": timer_17b8dfc_sites,
        "hram_refs": hram_refs,
    }


def check_assertions(res: dict[str, object]) -> list[str]:
    errs: list[str] = []
    if not res["reg_hits"]:
        errs.append("missing #0x41 <-> 0x184fd2c registration at 0x18c599c")
    missing_toks = [tok for tok, ok in res["handler_tokens"].items() if not ok]
    if missing_toks:
        errs.append(f"handler 0x184fd2c missing tokens: {missing_toks}")
    if not res["af8_sites"]:
        errs.append("no +0xaf8 sites found")
    if not res["timer_17b8dfc_sites"]:
        errs.append("no 0x017b8dfc timer sites found")
    return errs


def run_selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "seg16_01792000.asm").write_text(
            " 184fd2c:\t4e 6f 4c 5b\t5b4c6f4e { \tcall 0x12b5bc8\n"
            " 184fd30:\t05 c0 9d a0\ta09dc005   \tallocframe(#0x28) }\n"
            " 184fd80:\t82 c0 d5 b0\tb0d5c082 { \tr2 = add(r21,#0xc04) }\n"
            " 184fd90:\t02 e0 95 a3\ta395e002   \tmemw(r21+#0xc08) = r0 }\n"
            " 184fd9c:\t82 de b5 b0\tb0b5de82 { \tr2 = add(r21,#0xaf4) }\n"
            " 184fdb0:\tc2 d7 95 93\t9395d7c2 { \tr2 = memw(r21+#0xaf8) }\n"
            " 184fdc0:\t98 c1 45 5b\t5b45c198 { \tcall 0x12780f0 }\n"
            " 184fe60:\t66 4f 76 5a\t5a764f66 { \tcall 0x1c01d2c }\n"
            " 184fe64:\t00 f7 35 b0\tb035f700   \tr0 = add(r21,#0x3b8) }\n"
            " 184fe68:\t82 c1 d5 b0\tb0d5c182 { \tr2 = add(r21,#0xc0c) }\n"
            " 184fe7c:\t04 e0 95 a3\ta395e004   \tmemw(r21+#0xc10) = r0 }\n"
            " 18c599c:\t80 e5 20 7c\t7c20e580   \tr1:0 = combine(##0x184fd2c,#0x41) }\n"
            " 18c59a0:\t5c 40 00 5a\t5a00405c { \tcall 0x18c5a58 }\n"
            " 190f52c:\t38 73 34 5b\t5b347338 { \tcall 0x12b5b9c\n"
            " 190f530:\t08 c0 9d a0\ta09dc008   \tallocframe(#0x40) }\n"
            " 190f5fc:\t20 e8 31 73\t7331e820 { \tr1:0 = combine(#0x41,r17) }\n"
            " 190f600:\te0 d9 2d 5b\t5b2dd9e0 { \tcall 0x127a9c0 }\n"
            " 190f610:\t00 00 00 00\t00000000 { \tr1 = #0x41 }\n"
            " 190f614:\t00 00 00 00\t00000000 { \tcall 0x127ac5c }\n"
            " 1a0c9c0:\t0c 49 15 5b\t5b15490c { \tcall 0x12b5bd8\n"
            " 1a0c9c4:\t04 c0 9d a0\ta09dc004   \tallocframe(#0x20) }\n"
            " 1a0ca38:\t82 c5 00 78\t7800c582   \tr2 = ##0x190f52c }\n"
            " 185787c:\t03 28 02 28\t28022803   \tr2 = ##0x147f000; \tr3 = #0x0 }\n"
        )
        (d / "seg7_01362000.asm").write_text(
            " 136fa90:\t92 70 e8 5b\t5be87092 { \tcall 0x12b5bb4\n"
            " 136fa94:\ta0 3c 02 7c\t7c023ca0   \tallocframe(#0x50) }\n"
            " 136fd70:\t70 40 e1 5b\t5be14070 { \tcall 0x1277e50\n"
            " 136fd78:\t80 e7 33 73\t7333e780   \tr1:0 = combine(##0x17b8dfc,r19) }\n"
        )
        res = analyze(d, quiet=True)
        errs = check_assertions(res)
        assert not errs, errs
        assert len(res["posters_ac5c"]) == 1 and res["posters_ac5c"][0][1] == 0x190F614
        assert len(res["posters_a9c0"]) == 1 and res["posters_a9c0"][0][1] == 0x190F600
        assert any(r_va == 0x1A0CA38 for _, _, ch in res["poster_chains"] for _, _, _, r_va, _, _ in ch)
        assert len(res["af8_bit3_ram_writers"]) == 0
        assert len(res["hram_refs"]["#27 word_f000"]) == 1
        assert len(res["hram_refs"]["#08 unknown_fdc0_fef4"]) == 0
    print("wifi-q6-rxpause-xref selftest: all passed")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--cache", type=Path, help="directory containing seg*.asm disassemblies")
    ap.add_argument("--check", action="store_true", help="exit non-zero if required registration/branch assertions fail")
    ap.add_argument("--selftest", action="store_true", help="run built-in synthetic self-test")
    args = ap.parse_args()

    if args.selftest:
        return run_selftest()
    if not args.cache:
        ap.error("--cache is required unless --selftest is given")

    res = analyze(args.cache, quiet=False)
    if args.check:
        errs = check_assertions(res)
        if errs:
            for e in errs:
                print(f"check FAIL: {e}", file=sys.stderr)
            return 1
        print("\ncheck: OK (registration, pause/resume branch tokens, +0xaf8 sites, and 0x017b8dfc timer sites verified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
