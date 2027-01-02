#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract shareable physical RAM intervals from the target's live flattened device tree."""
import argparse
import json
from pathlib import Path
import re
import runpy
import struct
import sys

ROOT = Path(__file__).resolve().parents[1]
_DYN = runpy.run_path(str(Path(__file__).resolve().with_name("muyu_memory_dynamic.py")))

# Single source of truth for memory constants and 12 GiB SKU top-reserve policy:
#   boot/darwin/muyu/MuyuMemoryFdt.h:21-23   (MM_PAGE_SIZE, MM_LOW_LIMIT, MM_MAIN_ALIGN)
#   boot/darwin/muyu/MuyuMemoryFdt.h:28-30   (MM_MUYU_12G_DRAM_SIZE, MM_MUYU_12G_TOP_RESERVE_START, MM_MUYU_12G_TOP_RESERVE_END)
#   boot/darwin/muyu/MuyuMemoryFdt.h:33-36   (MM_MAX_BANKS, MM_MAX_MAIN, MM_MAX_EXCLUDED, MM_MAX_OUTSIDE)
#   boot/darwin/muyu/MuyuMemoryFdt.h:49-52   (auto=0, none=MM_FLAG_SKU_TOP_RESERVE_NONE, 12g=MM_FLAG_SKU_TOP_RESERVE_12G)
#   boot/darwin/muyu/MuyuMemoryFdt.c:655-668 (SM8635 12 GiB geometry check & fail-closed mismatch)
#   boot/darwin/muyu/MuyuMemoryFdt.c:708-727 (deduplicated insertion of [0xafff00000, 0xb00000000))
PAGE = _DYN["PAGE"]
LOW_LIMIT = _DYN["LOW_LIMIT"]
MAIN_ALIGN = _DYN["MAIN_ALIGN"]
MUYU_12G_DRAM_SIZE = _DYN["MUYU_12G_DRAM_SIZE"]
MUYU_12G_TOP_RESERVE_START = _DYN["MUYU_12G_TOP_RESERVE_START"]
MUYU_12G_TOP_RESERVE_END = _DYN["MUYU_12G_TOP_RESERVE_END"]
SKU_TOP_RESERVE_MODES = _DYN["SKU_TOP_RESERVE_MODES"]
MAX_BANKS = _DYN["MAX_BANKS"]
MAX_MAIN = _DYN["MAX_MAIN"]
MAX_EXCLUDED = _DYN["MAX_EXCLUDED"]
MAX_OUTSIDE = _DYN["MAX_OUTSIDE"]
# Conservative single-window staging XNU_RAM inside real RAM on 8G/12G/16G SKUs
# (verified hole-free on muyu-memory-8g.json, muyu-memory-12g.json, and muyu-live-fdt.dtb).
UNIVERSAL_STAGING_BASE = 0x880000000
UNIVERSAL_STAGING_END = 0x8AF900000
UNIVERSAL_STAGING_SIZE = UNIVERSAL_STAGING_END - UNIVERSAL_STAGING_BASE  # 0x2f900000 (761 MiB)
MEMORY_MODE_UNIVERSAL_STAGING = "universal-staging"
MEMORY_MODE_STATIC = "static"
MemoryLayoutError = _DYN["MemoryLayoutError"]
PreInjectedFdtError = _DYN["PreInjectedFdtError"]
LayoutMismatchError = _DYN["LayoutMismatchError"]
LiveFdtError = _DYN["LiveFdtError"]
STOCK_DTB_MAX_SIZE = _DYN["STOCK_DTB_MAX_SIZE"]
validate_pack_dtb = _DYN["validate_pack_dtb"]
inspect_pack_dtb = _DYN["inspect_pack_dtb"]
_COMMENT_RE = re.compile(r'//[^\n]*|/\*.*?\*/', re.DOTALL)


def board_reserved(dts_text=None):
    """Parse all /reserved-memory child regs from boards/muyu/muyu.dts using balanced braces."""
    if dts_text is None:
        dts_text = (ROOT / 'boards/muyu/muyu.dts').read_text()
    raw = _COMMENT_RE.sub('', dts_text)
    match = re.search(r'\breserved-memory\s*\{', raw)
    if not match:
        raise ValueError('Missing reserved-memory block in board DTS')
    depth = 1
    pos = match.end()
    while pos < len(raw) and depth > 0:
        ch = raw[pos]
        if ch == '{':
            depth += 1
        elif ch == '}':
            depth -= 1
        pos += 1
    if depth != 0:
        raise ValueError('Unbalanced braces in reserved-memory block')
    block = raw[match.end():pos - 1]
    for prop in ('#address-cells', '#size-cells'):
        cell_match = re.search(rf'{prop}\s*=\s*<([^>]+)>', block)
        if not cell_match or int(cell_match.group(1).strip(), 0) != 2:
            raise ValueError(f'Board DTS reserved-memory requires {prop} = <2>')
    regions = []
    for cells in re.findall(r'\breg\s*=\s*<([^>]+)>', block):
        nums = [int(x, 0) for x in cells.split()]
        if not nums or len(nums) % 4 != 0:
            raise ValueError(f'Board DTS reg cell count must be a positive multiple of 4: {cells!r}')
        if any(not 0 <= n < (1 << 32) for n in nums):
            raise ValueError(f'Board DTS reg cell out of uint32 range: {cells!r}')
        for i in range(0, len(nums), 4):
            regions.extend(pairs(struct.pack('>4I', *nums[i:i + 4])))
    if not regions:
        raise ValueError('Board DTS reserved-memory contains no reg intervals')
    return regions


merge = _DYN["merge"]
subtract = _DYN["subtract"]
intersection = _DYN["intersection"]
sku_top_reservations = _DYN["sku_top_reservations"]
verify_boot_bundle_memory = _DYN["verify_boot_bundle_memory"]


def nodes(blob):
    magic, size, off, strings, reserves, _, _, _, string_size, struct_size = struct.unpack_from('>10I', blob)
    if magic != 0xd00dfeed or size > len(blob) or off + struct_size > size or strings + string_size > size:
        raise ValueError('Invalid flattened device tree')
    reserved = []
    while True:
        a, n = struct.unpack_from('>QQ', blob, reserves)
        reserves += 16
        if a == n == 0:
            break
        reserved.append([a, a+n])
    props, stack = {}, []
    while True:
        tag, = struct.unpack_from('>I', blob, off)
        off += 4
        if tag == 1:
            end = blob.index(0, off)
            stack.append(blob[off:end].decode())
            off = (end + 4) & ~3
        elif tag == 2:
            stack.pop()
        elif tag == 3:
            n, key = struct.unpack_from('>II', blob, off)
            off += 8
            key = blob[strings+key:blob.index(0, strings+key)].decode()
            props.setdefault('/'.join(stack), {})[key] = blob[off:off+n]
            off = (off+n+3) & ~3
        elif tag == 9:
            return props, reserved
        elif tag != 4:
            raise ValueError('Invalid FDT structure token')


def pairs(data):
    return [[a, a+n] for a, n in struct.iter_unpack('>QQ', data) if n]


def extract(path, *, sku_top_reserve):
    compat, _, _ = _DYN["extract_from_fdt"](
        Path(path).read_bytes(),
        board_dts=None,
        board_reserved=board_reserved(),
        sku_top_reserve=sku_top_reserve,
    )
    return compat


def physical_layout(banks, hlos, reserved, *, sku_top_reserve):
    return _DYN["physical_layout"](
        banks,
        hlos,
        reserved,
        board_reserved=board_reserved(),
        sku_top_reserve=sku_top_reserve,
    )


# Keep default 'auto' until all callers pass an explicit sku_top_reserve policy.
def load(path, *, sku_top_reserve="auto"):
    if not path or not Path(path).is_file():
        raise ValueError('Provide --memory-map from tools/muyu-memory.py --fdt TARGET.dtb --output muyu-memory.json')
    _, layout = _DYN["load_json_layout"](
        Path(path),
        board_dts=None,
        board_reserved=board_reserved(),
        sku_top_reserve=sku_top_reserve,
    )
    return layout


def fd_map(info, text, *, universal_staging=True):
    """Keep boot-owned low buffers until handoff; only offer real ABL pages.

    With ``universal_staging=True`` (default), emit a single conservative
    ``XNU_RAM`` staging window ``[0x880000000, 0x8af900000)`` (761 MiB) verified
    to lie wholly inside ``info['main']`` with zero overlap against ``excluded``
    or ``reserved``, so one ``muyu-esp.fd`` works safely across 8G/12G/16G SKUs.
    Set ``universal_staging=False`` for legacy per-SKU ``XNU_RAM*`` expansion.
    """
    low = info['outside']
    covered, fixed, rows = [], [], []
    row_pattern = re.compile(r'\s*\{"([^"]+)",\s*(0x[0-9a-f]+),\s*(0x[0-9a-f]+),\s*(.+?)\},', re.I)
    def row(name,a,b,attrs):
        return f'  {{"{name}", {a:#x}ULL, {b-a:#x}ULL, {attrs}}},\n'
    for line in text.splitlines(keepends=True):
        match = row_pattern.fullmatch(line.rstrip())
        if not match:
            rows.append(line)
            continue
        name, addr, size, attrs = match.groups()
        a = int(addr,16)
        b = a + int(size,16)
        spans = intersection(low, a,b)
        if not spans:
            rows.append(line)
            continue
        covered += spans
        if name == 'DXE_Heap':
            # SEC's HOB constructor uses the first contiguous heap by name.
            for i,(x,y) in enumerate(spans):
                rows.append(row(name if not i else f'DXE_Heap{i}',x,y,attrs))
        elif name in ('Kernel','PIL_Reserved'):
            for i,(x,y) in enumerate(subtract([[a,b]],spans)):
                rows.append(row(f'{name}Held{i}',x,y,attrs))
            for i,(x,y) in enumerate(spans):
                rows.append(row(f'{name}Boot{i}',x,y,'AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN'))
        else:
            rows.append(line)
            # Device memory, which GetMemoryMap omits, and reserved or runtime
            # rows stay the firmware's.
            if any(word in attrs.split(',')[0] for word in ('NoHob','AddDev')) or re.search(r'\b(Reserv|RtData|RtCode|MmIO)\b',attrs):
                fixed += spans
    additions = []
    for i,(a,b) in enumerate(subtract(low,covered)):
        additions.append(row(f'ABL_Boot{i}',a,b,'AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN'))
    if universal_staging:
        sa, sb = UNIVERSAL_STAGING_BASE, UNIVERSAL_STAGING_END
        if intersection(info['main'], sa, sb) != [[sa, sb]]:
            raise ValueError(
                f'Universal staging window [{sa:#x}, {sb:#x}) is not fully contained in main RAM'
            )
        for label in ('excluded', 'reserved'):
            overlap = intersection(info.get(label, ()), sa, sb)
            if overlap:
                raise ValueError(
                    f'Universal staging window [{sa:#x}, {sb:#x}) overlaps {label}: {overlap}'
                )
        additions.append(row('XNU_RAM', sa, sb, 'AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN'))
    else:
        for i,(a,b) in enumerate(info['main']):
            additions.append(row('XNU_RAM' if not i else f'XNU_RAM{i}',a,b,'AddMem, SYS_MEM, SYS_MEM_CAP, BsData, WRITE_BACK_XN'))
    # Map the complete retained console, framebuffer report and pmsg region.
    dts = (ROOT/'boards/muyu/muyu.dts').read_text()
    match = re.search(r'ramoops@[0-9a-f]+\s*\{[^}]*reg\s*=\s*<([^>]+)>',dts)
    ra,rb = pairs(struct.pack('>4I',*(int(x,0) for x in match[1].split())))[0]
    ramoops_covered = False
    for line in rows:
        m = row_pattern.fullmatch(line.rstrip())
        if not m:
            continue
        _, addr, size, attrs = m.groups()
        ea = int(addr, 16)
        eb = ea + int(size, 16)
        if ra < eb and rb > ea:
            if not (ra >= ea and rb <= eb and re.search(r'\bReserv\b', attrs) and 'UNCACHED' in attrs):
                raise ValueError(f'Ramoops [{ra:#x}, {rb:#x}) conflicts with {m.group(1)} [{ea:#x}, {eb:#x}) ({attrs})')
            ramoops_covered = True
            break
    if not ramoops_covered:
        additions.append(row('Ramoops',ra,rb,'AddMem, MEM_RES, UNCACHEABLE, Reserv, UNCACHED_UNBUFFERED_XN'))
    return ''.join(rows).replace('  // Other Memory Regions',''.join(additions)+'  // Other Memory Regions'), subtract(low,fixed)


def c_header(info, eligible):
    main = info['main']
    lines = ['// SPDX-License-Identifier: BSD-2-Clause-Patent', 'struct memory_run { UINT64 base, size; };',
             f'#define MAIN_BASE {main[0][0]:#x}ULL',f'#define MAIN_SPAN {main[-1][1]-main[0][0]:#x}ULL',
             f'#define MAIN_USABLE {sum(b-a for a,b in main):#x}ULL']
    for key,rows in [('DdrBanks',info['banks']),('MainHoles',info['excluded']),('OutsideInput',info['outside']),
                     ('OutsideEligible',eligible)]:
        elems = ', '.join(f'{{{a:#x}ULL,{b-a:#x}ULL}}' for a,b in rows)
        lines += [f'static const struct memory_run {key}[] = {{{elems}}};']
    return '\n'.join(lines)+'\n'


def update_adt(blob, info):
    """Update only /chosen; preserve every unrelated byte and the board identity."""
    if "main_span" not in info or "dram_base" not in info or "dram_size" not in info:
        banks = info["banks"]
        main = info["main"]
        info = {
            **info,
            "dram_base": banks[0][0],
            "dram_size": sum(b - a for a, b in banks),
            "main_span": main[-1][1] - main[0][0],
        }
    return _DYN["update_adt_chosen"](blob, info)


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    src = p.add_mutually_exclusive_group(required=True)
    src.add_argument('--fdt', type=Path)
    src.add_argument('--memory-map', type=Path, help='existing muyu-memory.json (for --verify-bundle)')
    p.add_argument('--output', type=Path)
    p.add_argument('--sku-top-reserve', choices=SKU_TOP_RESERVE_MODES, default='auto',
                   help='12 GiB top 1 MiB (0xafff00000..0xb00000000) policy: auto, none, or 12g')
    p.add_argument('--verify-bundle', type=Path,
                   help='verify BOOT.BIN or boot.img /chosen memory map against FDT/memory-map window')
    args = p.parse_args()
    if args.verify_bundle is not None:
        if args.output is not None:
            p.error('--verify-bundle is read-only and cannot be combined with --output')
    elif args.output is None or args.fdt is None:
        p.error('--fdt and --output are required unless --verify-bundle is specified')
    try:
        if args.verify_bundle is not None:
            if args.fdt is not None:
                # CLI argparse layer owns the default --sku-top-reserve='auto'.
                _, layout, _ = _DYN["extract_from_fdt"](
                    args.fdt.read_bytes(),
                    board_dts=None,
                    board_reserved=board_reserved(),
                    sku_top_reserve=args.sku_top_reserve,
                )
            else:
                # CLI argparse layer owns the default --sku-top-reserve='auto'.
                layout = load(args.memory_map, sku_top_reserve=args.sku_top_reserve)
            report = verify_boot_bundle_memory(args.verify_bundle.read_bytes(), layout)
            print(json.dumps(report, indent=2, sort_keys=True))
        else:
            # CLI argparse layer owns the default --sku-top-reserve='auto'.
            info = extract(args.fdt, sku_top_reserve=args.sku_top_reserve)
            args.output.parent.mkdir(parents=True, exist_ok=True)
            args.output.write_text(json.dumps(info, indent=2) + '\n')
            print(args.output)
    except (ValueError, OSError, json.JSONDecodeError) as exc:
        print(f'ERROR: {exc}', file=sys.stderr)
        sys.exit(1)
