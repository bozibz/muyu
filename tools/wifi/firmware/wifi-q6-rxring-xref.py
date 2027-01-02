#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline Hexagon static cross-reference of Q6 rx_ring[i].hw in amss20.bin.

    python3 tools/wifi/firmware/wifi-q6-rxring-xref.py [--fw ../muyu-private-dump/os4040/firmware/kiwi/amss20.bin] [--objdump llvm-objdump] [--cache DIR]

Disassembles all executable PT_LOAD segments of amss20.bin, locates references to the
rx_ring[i].hw table (0x15189f8 + idx*0x130 + mac*0x98) and dst_ring[i].hw table (0x1519250),
lists reads/writes to key hw offsets (+0x34/+0x38/+0x3c/+0x40/+0x70/+0x72/+0x74/+0x76/+0x94),
checks 0xe094xxxx / 0x147f3xx / 0x40000 / 0x80000 xrefs, and traces up to 4 caller levels.
Prints facts only; ROM addresses (0x01c00000..0x01ffffff) are marked not-in-image.
"""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
FIRMWARE_SHA256 = 'bccb924d0482c1da5b960a7eef4a6e2850c25c211b5464db36acce877256832d'
ROM_START = 0x01c00000
ROM_END = 0x02000000

KEY_FUNCTIONS = [
    ('wal_rx_ring_setup', 0x189be7c, 0x189c6f0),
    ('idx0_setup', 0x189bc40, 0x189be78),
    ('idx3_setup', 0x189c6f4, 0x189c7fc),
    ('idx1_dst0_wrap', 0x189cb50, 0x189cbe0),
    ('htt_rx_ring_setup', 0x189c800, 0x189cb4c),
    ('internal_idx1_init', 0x18b6c7c, 0x18b6e80),
    ('rx_ring_cb_0x60', 0x1853748, 0x18537c0),
    ('rx_ring_cb_0x40_walk', 0x18510dc, 0x1851324),
    ('rx_ring_idle_check', 0x18d64dc, 0x18d65b0),
    ('rx_ring_hw_dump_or_cfg', 0x19291a0, 0x19293b0),
    ('get_rx_ring_hw', 0x13691dc, 0x13691f0),
    ('get_dst_ring_hw', 0x13691f4, 0x1369208),
]


def require(cond, msg):
    if not cond:
        raise ValueError(msg)


def exec_segments(data):
    phoff = struct.unpack_from('<I', data, 28)[0]
    count = struct.unpack_from('<H', data, 44)[0]
    segs = []
    for i in range(count):
        kind, off, va, _, filesz, _, flags, _ = struct.unpack_from('<8I', data, phoff + 32 * i)
        if kind == 1 and filesz and (flags & 1):
            segs.append((i, va, off, filesz, flags))
    return segs


def wrap_elf(code, va, path):
    shstr = b'\0.text\0.shstrtab\0'
    text_off = 52
    shstr_off = text_off + len(code)
    shoff = (shstr_off + len(shstr) + 3) & ~3
    header = struct.pack('<16sHHIIIIIHHHHHH', b'\x7fELF\x01\x01\x01' + b'\0' * 9,
                         1, 164, 1, 0, 0, shoff, 0, 52, 0, 0, 40, 3, 2)

    def section(name, kind, flags, addr, off, size):
        return struct.pack('<IIIIIIIIII', name, kind, flags, addr, off, size, 0, 0, 4, 0)

    table = (section(0, 0, 0, 0, 0, 0) +
             section(1, 1, 6, va, text_off, len(code)) +
             section(7, 3, 0, 0, shstr_off, len(shstr)))
    blob = header + code + shstr
    blob += b'\0' * (shoff - len(blob)) + table
    path.write_bytes(blob)


def load_disassembly(tool, data, segs, cache_dir):
    asms = {}
    for idx, va, off, sz, _flags in segs:
        asm_path = cache_dir / f'seg{idx}_{va:08x}.asm'
        if not asm_path.exists():
            elf_path = cache_dir / f'seg{idx}.elf'
            wrap_elf(data[off:off + sz], va, elf_path)
            txt = subprocess.check_output([tool, '-d', '--mcpu=hexagonv73', str(elf_path)], text=True)
            asm_path.write_text(txt)
            elf_path.unlink()
        asms[asm_path.name] = asm_path.read_text().splitlines()
    return asms


def parse_line(line):
    m = re.match(r'^\s*([0-9a-f]+):\s+(?:[0-9a-f]{2}\s+)+\s*[0-9a-f]+\s+(?:\{\s*)?(.*)$', line)
    if not m:
        return None, None
    return int(m.group(1), 16), m.group(2).rstrip(' }').strip()


def func_start(lines, idx):
    for j in range(idx, max(-1, idx - 1200), -1):
        if 'allocframe(' in lines[j]:
            if j > 0 and 'call 0x12b5' in lines[j - 1]:
                va, _ = parse_line(lines[j - 1])
                if va is not None:
                    return va
            va, _ = parse_line(lines[j])
            if va is not None:
                return va
    return 0


def format_target(va):
    if ROM_START <= va < ROM_END:
        return f'{va:#010x} [ROM: 不在镜像内]'
    return f'{va:#010x}'


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--fw', default=str(ROOT.parent / 'muyu-private-dump/os4040/firmware/kiwi/amss20.bin'))
    ap.add_argument('--objdump')
    ap.add_argument('--cache')
    args = ap.parse_args()

    tool = args.objdump or shutil.which('llvm-objdump') or '/opt/homebrew/opt/llvm/bin/llvm-objdump'
    data = Path(args.fw).read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    require(digest == FIRMWARE_SHA256, f'amss20.bin sha256 mismatch: {digest}')

    segs = exec_segments(data)
    if args.cache:
        cache_dir = Path(args.cache)
        cache_dir.mkdir(parents=True, exist_ok=True)
        asms = load_disassembly(tool, data, segs, cache_dir)
    else:
        with tempfile.TemporaryDirectory() as tmp:
            asms = load_disassembly(tool, data, segs, Path(tmp))

    print(f'amss20.bin sha256={digest[:16]}... exec_segments={len(segs)}')

    # (b) References to hw tables 0x15189f8 / 0x1518b28 / 0x1518c58 / 0x15188c8 / 0x1519250
    hw_pat = re.compile(r'0x1518(?:9f8|b28|c58|d88|8c8|a20)|0x1519250|22121976')
    print('\n=== [1] rx_ring/dst_ring hw table references ===')
    for seg_name, lines in sorted(asms.items()):
        for i, l in enumerate(lines):
            if hw_pat.search(l):
                va, insn = parse_line(l)
                if va is not None:
                    fn = func_start(lines, i)
                    print(f'  {seg_name} func={fn:#010x} at {va:#010x}: {insn}')

    # (c) Reads/writes to +0x34, +0x38, +0x3c, +0x40, +0x70, +0x72, +0x74, +0x76, +0x94
    off_pat = re.compile(r'mem(?:w|h|uh|b|ub|d)\([^)]*\+#0x(34|38|3c|40|70|72|74|76|94)\b')
    print('\n=== [2] Offset accesses (+0x34/38/3c/40/70/72/74/76/94) in key functions ===')
    for fname, s, e in KEY_FUNCTIONS:
        hits = []
        for seg_name, lines in asms.items():
            for l in lines:
                va, insn = parse_line(l)
                if va is not None and s <= va <= e and off_pat.search(insn):
                    if 'r29+' in insn:
                        continue
                    rw = 'W' if re.search(r'mem(?:w|h|b|d)\([^)]*\)\s*[|&]?=', insn) else 'R'
                    hits.append(f'    {va:#010x} [{rw}]: {insn}')
        print(f'  {fname} ({s:#010x}..{e:#010x}): {len(hits)} non-stack hits')
        for h in hits:
            print(h)

    # (d) 0x40000 / 0x80000 / 0x10 / 0x40 near hw/0xe094 writes; 0xe09430xx / 0xe094553x / 0xe09467xx
    print('\n=== [3] UMAC RXDMA BAR0 (0xe09430xx/553x/673x/674x) and 0x147f3xx references ===')
    bar_pat = re.compile(r'0xe09430[0-9a-f]{2}|0xe094553[0-9a-f]|0xe09467[34][0-9a-f]|-0x1f6bcf[0-9a-f]{2}|0x147f3[0-9a-f]{2}')
    bar_hits = []
    for seg_name, lines in sorted(asms.items()):
        for i, l in enumerate(lines):
            if bar_pat.search(l):
                va, insn = parse_line(l)
                if va is not None:
                    fn = func_start(lines, i)
                    bar_hits.append(f'  {seg_name} func={fn:#010x} at {va:#010x}: {insn}')
    for h in bar_hits[:60]:
        print(h)
    if len(bar_hits) > 60:
        print(f'  ... ({len(bar_hits) - 60} total hits truncated)')

    # (e) Check 0x147f30c / 0x147f318 / 0x147f31c literals explicitly
    sram_tp_pat = re.compile(r'0x147f3(?:0c|18|1c)|21492492|21492504|21492508')
    sram_hits = sum(1 for lines in asms.values() for l in lines if sram_tp_pat.search(l))
    print(f'\n=== [4] Direct literal references to 0x0147f30c/318/31c in amss20.bin: {sram_hits} ===')
    if sram_hits == 0:
        print('  (none in file-backed segments; wal_rx_ring_setup delegates hw+0x20/0x30/0x60 init to ROM 0x01c9488c/0x01c94858/0x01c9486c [ROM: 不在镜像内])')

    # (f) Build call/combine registration graph and trace 4 levels up
    call_map = {}
    reg_map = {}
    call_re = re.compile(r'\b(?:call|jump)\s+0x([0-9a-f]+)')
    comb_re = re.compile(r'combine\(##0x([0-9a-f]+),#(0x[0-9a-f]+|\d+)\)')
    for seg_name, lines in asms.items():
        for i, l in enumerate(lines):
            va, insn = parse_line(l)
            if va is None:
                continue
            m = call_re.search(insn)
            if m:
                t = int(m.group(1), 16)
                fn = func_start(lines, i)
                call_map.setdefault(t, []).append((fn, va, seg_name))
            m2 = comb_re.search(insn)
            if m2:
                t = int(m2.group(1), 16)
                fn = func_start(lines, i)
                reg_map.setdefault(t, []).append((fn, va, m2.group(2)))

    seeds = [
        ('idx0_setup', 0x189bc40),
        ('idx3_setup', 0x189c6f4),
        ('idx1_dst0_wrap', 0x189cb50),
        ('internal_idx1_init', 0x18b6c7c),
        ('htt_rx_ring_setup', 0x189c800),
    ]
    print('\n=== [5] Caller trees (up to 4 levels) ===')
    for label, seed in seeds:
        print(f'  {label} ({seed:#010x}):')
        frontier = {seed}
        seen = {seed}
        for depth in range(1, 5):
            nxt = set()
            for t in sorted(frontier):
                for fn, va, mid in reg_map.get(t, []):
                    print(f'    L{depth}: {t:#010x} registered with msg/id {mid} in func {fn:#010x} at {va:#010x}')
                for fn, va, seg_name in call_map.get(t, []):
                    tag = ''
                    if 0x192b694 <= fn <= 0x192bd00:
                        tag = ' [HTT 0x0b handler]'
                    elif 0x192c544 <= fn <= 0x192ca00:
                        tag = ' [HTT 0x0c handler]'
                    elif 0x191a628 <= fn <= 0x191a900:
                        tag = ' [wal_rx_init]'
                    elif 0x191a938 <= fn <= 0x191ab40:
                        tag = ' [thread msg 0x3f handler]'
                    print(f'    L{depth}: {t:#010x} <- func {format_target(fn)} (at {va:#010x}, {seg_name}){tag}')
                    if fn and fn not in seen and not (ROM_START <= fn < ROM_END):
                        seen.add(fn)
                        nxt.add(fn)
            frontier = nxt
            if not frontier:
                break
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (ValueError, subprocess.CalledProcessError) as err:
        print('FAIL:', err, file=sys.stderr)
        sys.exit(1)
