#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Validate and disassemble captured Q6 ROM windows, checking Boot 75 Hexagon backtrace consistency."""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

UPPER_BOOT75_LRS: tuple[int, ...] = (
    0x01CBBC24,
    0x01C01BFC,
    0x01CBBEDC,
    0x01D1A560,
    0x01CBBFC4,
)
LOWER_BOOT75_LRS: tuple[int, ...] = (
    0x0121DC58,
    0x0127A694,
    0x01279DD4,
    0x0127A108,
    0x01279E48,
    0x01293864,
)

VA_LINE_RE = re.compile(r"^\s*([0-9a-fA-F]+):\s+")
CALL_JUMP_RE = re.compile(r"\b(call|jump)\s+0x([0-9a-fA-F]+)\b")
TOKEN_PATTERNS: tuple[tuple[str, re.Pattern[str]], ...] = (
    ("#0x34d (845)", re.compile(r"#0x34d\b", re.I)),
    ("#0xaf4", re.compile(r"#0xaf4\b", re.I)),
    ("#0xaf8", re.compile(r"#0xaf8\b", re.I)),
    ("#0xafc", re.compile(r"#0xafc\b", re.I)),
    ("#0x3b8", re.compile(r"#0x3b8\b", re.I)),
    ("tstbit(#0x3)", re.compile(r"tstbit\([^)]*,#0x3\)", re.I)),
    ("set/clrbit(#0x3)", re.compile(r"(?:setbit|clrbit)\((?:[^,]*,)?#0x3\)", re.I)),
)


def load_wrap_elf():
    xref_path = Path(__file__).resolve().with_name("wifi-q6-rxring-xref.py")
    spec = importlib.util.spec_from_file_location("wifi_q6_rxring_xref", xref_path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.wrap_elf


def resolve_objdump(explicit: str | None) -> str | None:
    if explicit:
        return explicit if Path(explicit).is_file() or shutil.which(explicit) else None
    found = shutil.which("llvm-objdump")
    if found:
        return found
    hb = Path("/opt/homebrew/opt/llvm/bin/llvm-objdump")
    return str(hb) if hb.is_file() else None


def ensure_safe_out_dir(out_dir: Path) -> None:
    repo_root = Path(__file__).resolve().parents[3].resolve()
    resolved = out_dir.resolve()
    if resolved == repo_root or repo_root in resolved.parents:
        raise ValueError(f"refusing to write Q6 ROM disassembly inside repository: {resolved}")


def parse_asm_packets(lines: list[str]) -> list[tuple[int, int, list[tuple[int, str]]]]:
    """Group disassembly lines into Hexagon packets: (start_va, end_va, [(va, line), ...])."""
    packets: list[tuple[int, int, list[tuple[int, str]]]] = []
    cur: list[tuple[int, str]] = []
    for ln in lines:
        m = VA_LINE_RE.match(ln)
        if not m:
            continue
        va = int(m.group(1), 16)
        if "{" in ln and cur:
            packets.append((cur[0][0], cur[-1][0], cur))
            cur = []
        cur.append((va, ln))
        if "}" in ln:
            packets.append((cur[0][0], cur[-1][0], cur))
            cur = []
    if cur:
        packets.append((cur[0][0], cur[-1][0], cur))
    return packets


def check_lr_preceded_by_call(packets: list[tuple[int, int, list[tuple[int, str]]]], lr: int) -> tuple[bool, str]:
    target_end = lr - 4
    for start_va, end_va, items in packets:
        if end_va == target_end:
            pkt_text = " | ".join(ln.split("\t")[-1].strip() for _, ln in items)
            has_call = bool(re.search(r"\bcallr?\b", pkt_text))
            return has_call, f"pkt 0x{start_va:08x}..0x{end_va:08x}: {pkt_text}"
    return False, f"no packet ending at 0x{target_end:08x}"


def process_capture(
    in_dir: Path,
    out_dir: Path,
    objdump: str | None = None,
    quiet: bool = False,
    allow_preexisting_asm: bool = False,
) -> dict[str, object]:
    ensure_safe_out_dir(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)

    manifest_path = in_dir / "manifest.json"
    manifest = json.loads(manifest_path.read_text())
    errors: list[str] = []
    by_name: dict[str, dict[str, object]] = {}

    for rec in manifest:
        name = rec["name"]
        va = int(rec["va"], 0) if isinstance(rec["va"], str) else int(rec["va"])
        length = int(rec["len"])
        exp_sha = rec["sha256"]
        p = in_dir / f"{name}.bin"
        if not p.is_file():
            errors.append(f"missing bin: {p.name}")
            continue
        data = p.read_bytes()
        if len(data) != length:
            errors.append(f"len mismatch {name}: got {len(data)}, manifest {length}")
        got_sha = hashlib.sha256(data).hexdigest()
        if got_sha != exp_sha:
            errors.append(f"sha256 mismatch {name}: got {got_sha}, manifest {exp_sha}")
        by_name[name] = {"name": name, "va": va, "len": length, "sha256": got_sha, "data": data}

    # Probe consistency checks
    if "probe_hi" in by_name and "probe_hi_end" in by_name:
        if by_name["probe_hi"]["sha256"] != by_name["probe_hi_end"]["sha256"]:
            errors.append("probe_hi != probe_hi_end")
    else:
        errors.append("missing probe_hi or probe_hi_end in manifest")
    if "probe_lo" in by_name and "probe_lo_dup" in by_name:
        if by_name["probe_lo"]["sha256"] != by_name["probe_lo_dup"]["sha256"]:
            errors.append("probe_lo != probe_lo_dup")

    # Select code windows (skip pure probe_* entries if w_* windows exist)
    code_entries = [v for k, v in by_name.items() if not k.startswith("probe_")]
    if not code_entries:
        code_entries = list(by_name.values())

    wrap_elf = load_wrap_elf()
    tool = resolve_objdump(objdump)
    window_asms: list[tuple[str, int, int, Path, list[str]]] = []

    for rec in sorted(code_entries, key=lambda r: int(r["va"])):
        name = str(rec["name"])
        va = int(rec["va"])
        length = int(rec["len"])
        asm_path = out_dir / f"rom_{va:08x}.asm"
        if allow_preexisting_asm and asm_path.is_file():
            lines = asm_path.read_text(errors="replace").splitlines()
        else:
            if not tool:
                raise RuntimeError("llvm-objdump not found")
            elf_path = out_dir / f".tmp_{va:08x}.elf"
            wrap_elf(rec["data"], va, elf_path)
            try:
                txt = subprocess.check_output([tool, "-d", "--mcpu=hexagonv73", str(elf_path)], text=True)
            finally:
                if elf_path.exists():
                    elf_path.unlink()
            asm_path.write_text(txt)
            lines = txt.splitlines()
        window_asms.append((name, va, length, asm_path, lines))

    # Backtrace consistency across covered Boot 75 LRs
    covered_ranges = [(va, va + length) for _, va, length, _, _ in window_asms]
    def is_covered(addr: int) -> bool:
        return any(lo <= addr < hi for lo, hi in covered_ranges)

    packets_by_win: dict[int, list[tuple[int, int, list[tuple[int, str]]]]] = {}
    insn_counts: dict[str, int] = {}
    token_hits: dict[str, list[tuple[str, int, str]]] = {lbl: [] for lbl, _ in TOKEN_PATTERNS}
    targets_all: set[int] = set()

    for name, va, length, _, lines in window_asms:
        packets_by_win[va] = parse_asm_packets(lines)
        cnt = 0
        for ln in lines:
            m_va = VA_LINE_RE.match(ln)
            if not m_va:
                continue
            cnt += 1
            lva = int(m_va.group(1), 16)
            for lbl, pat in TOKEN_PATTERNS:
                if pat.search(ln):
                    token_hits[lbl].append((name, lva, " ".join(ln.strip().split())[:105]))
            for m_cj in CALL_JUMP_RE.finditer(ln):
                targets_all.add(int(m_cj.group(2), 16))
        insn_counts[name] = cnt

    bt_results: list[tuple[int, bool, str]] = []
    for lr in UPPER_BOOT75_LRS + LOWER_BOOT75_LRS:
        win_match = next(((va, packets_by_win[va]) for _, va, length, _, _ in window_asms if va <= lr < va + length), None)
        if win_match is None:
            continue
        ok, desc = check_lr_preceded_by_call(win_match[1], lr)
        bt_results.append((lr, ok, desc))
        if not ok:
            errors.append(f"backtrace mismatch at LR 0x{lr:08x}: {desc}")

    uncovered_rom_targets = sorted(
        t for t in targets_all
        if ((0x01C00000 <= t < 0x02000000) or (0x01200000 <= t < 0x01362000)) and not is_covered(t)
    )

    if not quiet:
        print("=== 1. Captured Q6 ROM Windows Summary ===")
        for name, va, length, asm_path, _ in window_asms:
            sha = str(by_name[name]["sha256"])
            print(f"  {name:<14} @0x{va:08x}..0x{va + length:08x} (0x{length:04x} B) insns={insn_counts[name]:<5} sha256={sha[:12]} -> {asm_path.name}")

        print(f"\n=== 2. Boot 75 Backtrace LR Consistency ({sum(1 for _, ok, _ in bt_results if ok)}/{len(bt_results)} OK) ===")
        for lr, ok, desc in bt_results:
            print(f"  LR 0x{lr:08x}: {'OK  ' if ok else 'FAIL'} | {desc[:110]}")

        print("\n=== 3. Key Token Hits (#0x34d, #0xaf4/#0xaf8/#0xafc, #0x3b8, bit3) ===")
        for lbl, _ in TOKEN_PATTERNS:
            hits = token_hits[lbl]
            print(f"  [{lbl}] ({len(hits)} hit(s)):")
            for wname, lva, txt in hits[:40]:
                print(f"    {wname:<12} @0x{lva:08x}: {txt}")
            if len(hits) > 40:
                print(f"    ... ({len(hits) - 40} more omitted)")

        print(f"\n=== 4. Uncovered ROM call/jump Targets ({len(uncovered_rom_targets)} unique, showing first 60) ===")
        for i in range(0, min(60, len(uncovered_rom_targets)), 6):
            chunk = uncovered_rom_targets[i : i + 6]
            print("  " + "  ".join(f"0x{t:08x}" for t in chunk))

    return {
        "errors": errors,
        "insn_counts": insn_counts,
        "bt_results": bt_results,
        "token_hits": token_hits,
        "uncovered_rom_targets": uncovered_rom_targets,
    }


def run_selftest() -> int:
    with tempfile.TemporaryDirectory() as td:
        root = Path(td)
        in_dir = root / "in"
        out_dir = root / "out"
        in_dir.mkdir()
        out_dir.mkdir()

        probe_b = b"\x01\x02\x03\x04" * 16
        win_b = b"\x00\xc0\x00\x7f" * 16
        (in_dir / "probe_hi.bin").write_bytes(probe_b)
        (in_dir / "probe_hi_end.bin").write_bytes(probe_b)
        (in_dir / "w_c01b00.bin").write_bytes(win_b)

        manifest = [
            {"name": "probe_hi", "va": "0x01c01d00", "len": len(probe_b), "sha256": hashlib.sha256(probe_b).hexdigest(), "time": "t0"},
            {"name": "w_c01b00", "va": "0x01c01be0", "len": len(win_b), "sha256": hashlib.sha256(win_b).hexdigest(), "time": "t1"},
            {"name": "probe_hi_end", "va": "0x01c01d00", "len": len(probe_b), "sha256": hashlib.sha256(probe_b).hexdigest(), "time": "t2"},
        ]
        (in_dir / "manifest.json").write_text(json.dumps(manifest))

        # Synthetic asm covering LR 0x01c01bfc preceded by call packet, plus #0x34d and #0xaf8 bit3
        (out_dir / "rom_01c01be0.asm").write_text(
            " 1c01bf0:\t00 00 00 00\t00000000 { \tr0 = #0x34d\n"
            " 1c01bf4:\t00 00 00 00\t00000000   \tr2 = add(r25,#0xaf8) }\n"
            " 1c01bf8:\t00 00 00 00\t00000000 { \tcall 0x1cbbc00\n"
            " 1c01bfc:\t00 00 00 00\t00000000   \tp0 = tstbit(r2,#0x3) }\n"
        )
        # Fix packet boundary so call packet ends at 0x1c01bf8 (= 0x1c01bfc - 4)
        (out_dir / "rom_01c01be0.asm").write_text(
            " 1c01bf0:\t00 00 00 00\t00000000 { \tr0 = #0x34d\n"
            " 1c01bf4:\t00 00 00 00\t00000000   \tr2 = add(r25,#0xaf8) }\n"
            " 1c01bf8:\t00 00 00 00\t00000000 { \tcall 0x1cbbc00 }\n"
            " 1c01bfc:\t00 00 00 00\t00000000 { \tp0 = tstbit(r2,#0x3) }\n"
        )

        res = process_capture(in_dir, out_dir, quiet=True, allow_preexisting_asm=True)
        assert not res["errors"], res["errors"]
        assert res["bt_results"] and res["bt_results"][0][0] == 0x01C01BFC and res["bt_results"][0][1] is True
        assert len(res["token_hits"]["#0x34d (845)"]) == 1
        assert len(res["token_hits"]["#0xaf8"]) == 1
        assert len(res["token_hits"]["tstbit(#0x3)"]) == 1
        assert 0x01CBBC00 in res["uncovered_rom_targets"]

        # Negative test: break call before LR 0x01c01bfc
        (out_dir / "rom_01c01be0.asm").write_text(
            " 1c01bf8:\t00 00 00 00\t00000000 { \tnop }\n"
            " 1c01bfc:\t00 00 00 00\t00000000 { \tnop }\n"
        )
        res_bad = process_capture(in_dir, out_dir, quiet=True, allow_preexisting_asm=True)
        assert any("backtrace mismatch" in e for e in res_bad["errors"]), res_bad["errors"]

    print("wifi-q6rom-disasm selftest: all passed")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--dir", type=Path, help="directory containing Q6 ROM .bin windows and manifest.json")
    ap.add_argument("--out", type=Path, help="output directory for rom_<va>.asm (must be outside repo)")
    ap.add_argument("--objdump", type=str, help="path to llvm-objdump")
    ap.add_argument("--check", action="store_true", help="exit non-zero if manifest/probe/backtrace checks fail")
    ap.add_argument("--selftest", action="store_true", help="run built-in synthetic self-test")
    args = ap.parse_args()

    if args.selftest:
        return run_selftest()
    if not args.dir or not args.out:
        ap.error("--dir and --out are required unless --selftest is given")

    res = process_capture(args.dir, args.out, objdump=args.objdump, quiet=False)
    errors = res["errors"]
    if errors:
        print("\n=== Validation Errors ===", file=sys.stderr)
        for e in errors:
            print(" ", e, file=sys.stderr)
        if args.check:
            return 1
    elif args.check:
        print("\ncheck: OK (all manifest hashes, probes, and Boot 75 backtrace LRs verified)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
