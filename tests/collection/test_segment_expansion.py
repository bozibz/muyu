#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for XnuPrelink-derived segment expansion in collection.py.

Covers:
  1. __DATA hole fill across root __DATA starting at DATA_START (preserving occupied kernel/kept ranges).
  2. __NATIVE_DATA overflow fallback (PAGE-aligned RW root segment strictly below DATA_START).
  3. __NATIVE_RODATA overflow split (header_reserve kept in __PRELINK_TEXT, read-only __TEXT sections moved
     into PAGE-aligned RO __NATIVE_RODATA strictly below __NATIVE_DATA/DATA_START, executable sections refused).
  4. Simultaneous __NATIVE_RODATA + __NATIVE_DATA ordering, alignment, and non-overlap guarantees.
  5. End-to-end kc_native.link() split execution on a synthetic arm64 relocatable Mach-O object + kext_header()
     inner LC_SEGMENT_64("__NATIVE_RODATA") verification.
"""
from __future__ import annotations

import ast
import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
COLLECTION_PY = REPO / "tools/build-support/collection.py"
PAGE = 0x4000
HDR = 0x1000
NEW_BASE = 0xfffffff007004000


def load_collection():
    spec = importlib.util.spec_from_file_location("collection_segexp_under_test", COLLECTION_PY)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


def make_minimal_kc_native_source() -> str:
    """Minimal synthetic kc_native.py matching the post-0002 patch shape for standalone testing."""
    return '''
import os
import struct

UNSIGNED, SUBTRACTOR, BRANCH26, PAGE21, PAGEOFF12, GOT_PAGE21, GOT_PAGEOFF12, POINTER_TO_GOT, TLVP_PAGE21, TLVP_PAGEOFF12, ADDEND, AUTH = range(12)

PLACEMENT = {
    ('__TEXT', '__text'): ('__TEXT_EXEC', '__text'),
    ('__TEXT', '__cstring'): ('__TEXT', '__cstring'),
    ('__TEXT', '__const'): ('__TEXT', '__const'),
    ('__DATA', '__data'): ('__DATA', '__data'),
    ('__DATA_CONST', '__const'): ('__DATA_CONST', '__const'),
}
SEGMENT_ORDER = ['__TEXT', '__TEXT_EXEC', '__DATA_CONST', '__DATA']
CONST_TO_TEXT = os.environ.get('KC_NATIVE_CONST_TO_TEXT', '0') == '1'


def kext_section(sect):
    seg, name = PLACEMENT[(sect['segment'], sect['name'])]
    if CONST_TO_TEXT and (seg, name) == ('__DATA_CONST', '__const') and not sect['nreloc']:
        return '__TEXT', '__const'
    return seg, name


class LinkError(Exception):
    pass


def cstr(raw):
    return raw.split(b'\\0')[0].decode()


class Object:
    def __init__(self, path):
        self.path = path
        with open(path, 'rb') as fh:
            data = self.data = bytearray(fh.read())
        magic, cpu, sub, kind, count, size, flags, _ = struct.unpack_from('<8I', data)
        if (magic, cpu, kind) != (0xfeedfacf, 0x100000c, 1):
            raise LinkError(f'{path}: not an arm64 object')
        self.sections, self.symbols = [], []
        offset = 32
        for _ in range(count):
            cmd, length = struct.unpack_from('<II', data, offset)
            if cmd == 0x19:
                for index in range(struct.unpack_from('<I', data, offset + 64)[0]):
                    name, seg, addr, size_, off, align, reloff, nreloc, sflags = struct.unpack_from('<16s16s2Q7I', data, offset + 72 + index * 80)[:9]
                    self.sections.append({'name': cstr(name), 'segment': cstr(seg), 'addr': addr, 'size': size_, 'offset': off, 'align': align,
                                          'reloff': reloff, 'nreloc': nreloc, 'flags': sflags, 'index': len(self.sections) + 1})
            elif cmd == 2:
                symoff, nsyms, stroff, strsize = struct.unpack_from('<4I', data, offset + 8)
                strings = bytes(data[stroff:stroff + strsize])
                for i in range(nsyms):
                    strx, kind_, sect, desc, value = struct.unpack_from('<IBBHQ', data, symoff + i * 16)
                    self.symbols.append({'name': strings[strx:strings.index(b'\\0', strx)].decode(), 'type': kind_, 'sect': sect, 'value': value})
            offset += length

    def placed(self):
        return [s for s in self.sections if (s['segment'], s['name']) in PLACEMENT]


def link(objects, resolve, allocate, header_reserve, data_reserve, start_symbol, stop_symbol):
    objs = [Object(p) for p in objects]
    layout = {seg: [] for seg in SEGMENT_ORDER}
    for obj in objs:
        for sect in obj.placed():
            seg, name = kext_section(sect)
            entries = layout[seg]
            slot = next((e for e in entries if e[0] == name), None)
            if slot is None:
                slot = (name, [])
                entries.append(slot)
            slot[1].append((obj, sect))
    got_names = []
    placement = {}
    segments = {}
    for seg in SEGMENT_ORDER:
        cursor = header_reserve if seg == '__TEXT' else data_reserve if seg == '__DATA' else 0
        order, spans = [], []
        for name, members in layout[seg]:
            start = None
            for obj, sect in members:
                align = 1 << sect['align']
                cursor = (cursor + align - 1) // align * align
                order.append((obj, sect, cursor))
                if start is None:
                    start = cursor
                cursor += sect['size']
            spans.append((name, start, cursor - start, members[0][1]['flags']))
        got_at = None
        commons = []
        size = (cursor + 15) // 16 * 16
        base = allocate(seg, size, 16)
        segments[seg] = {'va': base, 'data': bytearray(size), 'sections': [], 'got_at': got_at}
        for obj, sect, at in order:
            placement[(id(obj), sect['index'])] = base + at
            if not sect['flags'] & 0xff in (1, 0xc, 0x12):
                segments[seg]['data'][at:at + sect['size']] = obj.data[sect['offset']:sect['offset'] + sect['size']]
        segments[seg]['sections'] = [(name, base + start, size, flags) for name, start, size, flags in spans if size]
    defined = {}
    for obj in objs:
        for symbol in obj.symbols:
            if symbol['type'] & 0x0e == 0x0e and symbol['type'] & 1 and not symbol['type'] & 0xe0:
                sect = obj.sections[symbol['sect'] - 1]
                if (id(obj), sect['index']) in placement:
                    defined[symbol['name']] = placement[(id(obj), sect['index'])] + symbol['value'] - sect['addr']
    sites = []
    for obj in objs:
        for sect in obj.placed():
            seg, name = kext_section(sect)
            info = segments[seg]
            base = placement[(id(obj), sect['index'])]
            buf, origin = info['data'], base - info['va']
            for i in range(sect['nreloc']):
                address, word = struct.unpack_from('<II', obj.data, sect['reloff'] + i * 8)
                symbolnum, pcrel, length, extern, kind = word & 0xffffff, word >> 24 & 1, word >> 25 & 3, word >> 27 & 1, word >> 28
                at = origin + address
                pc = base + address
                if kind == PAGE21:
                    sym = obj.symbols[symbolnum]
                    s = obj.sections[sym['sect'] - 1]
                    target = placement[(id(obj), s['index'])] + sym['value'] - s['addr']
                    imm = ((target >> 12) - (pc >> 12))
                    word_ = struct.unpack_from('<I', buf, at)[0]
                    struct.pack_into('<I', buf, at, word_ & 0x9f00001f | (imm & 3) << 29 | (imm >> 2 & 0x7ffff) << 5)
    for need in (start_symbol, stop_symbol):
        if need not in defined:
            raise LinkError(f'the kext does not define {need}')
    return {'segments': segments, 'sites': sites, 'symbols': defined}
'''


def build_synthetic_object(path: Path, *, ro_flags: int = 0x2, ro_bytes: bytes = b"hello-rodata\0\0\0\0") -> None:
    """Build a minimal relocatable arm64 Mach-O with __TEXT,__text + __TEXT,__cstring (with ADRP reloc)."""
    # Section 1: __TEXT,__text (4 bytes: adrp x0, #0)
    text_bytes = struct.pack("<I", 0x90000000)
    # Section 2: __TEXT,__cstring (ro_bytes)
    names = ["_test_start", "_test_stop", "_ro_sym"]
    strings = b"\0" + b"\0".join(n.encode() for n in names) + b"\0"
    str_offs = {}
    pos = 1
    for n in names:
        str_offs[n] = pos
        pos += len(n) + 1

    # 1 LC_SEGMENT_64 (2 sections) + 1 LC_SYMTAB
    seg_cmd_size = 72 + 2 * 80
    sym_cmd_size = 24
    cmds_size = seg_cmd_size + sym_cmd_size
    text_off = 32 + cmds_size
    ro_off = text_off + len(text_bytes)
    reloc_off = ro_off + len(ro_bytes)
    # 1 PAGE21 relocation in __text referencing symbol 2 (_ro_sym): kind=3 (PAGE21), extern=1, len=2, pcrel=1
    reloc = struct.pack("<II", 0, 2 | (1 << 24) | (2 << 25) | (1 << 27) | (3 << 28))
    symtab_off = reloc_off + len(reloc)
    syms = b"".join([
        struct.pack("<IBBHQ", str_offs["_test_start"], 0x0f, 1, 0, 0),
        struct.pack("<IBBHQ", str_offs["_test_stop"], 0x0f, 1, 0, 0),
        struct.pack("<IBBHQ", str_offs["_ro_sym"], 0x0f, 2, 0, len(text_bytes)),
    ])
    stroff = symtab_off + len(syms)

    hdr = struct.pack("<8I", 0xfeedfacf, 0x100000c, 0, 1, 2, cmds_size, 0, 0)
    seg = struct.pack("<II16s4Q4I", 0x19, seg_cmd_size, b"", 0, len(text_bytes) + len(ro_bytes),
                      text_off, len(text_bytes) + len(ro_bytes), 7, 7, 2, 0)
    sec1 = struct.pack("<16s16s2Q8I", b"__text", b"__TEXT", 0, len(text_bytes), text_off, 2, reloc_off, 1,
                       0x80000400, 0, 0, 0)
    sec2 = struct.pack("<16s16s2Q8I", b"__cstring", b"__TEXT", len(text_bytes), len(ro_bytes), ro_off, 4, 0, 0,
                       ro_flags, 0, 0, 0)
    symcmd = struct.pack("<6I", 2, 24, symtab_off, len(names), stroff, len(strings))
    path.write_bytes(hdr + seg + sec1 + sec2 + symcmd + text_bytes + ro_bytes + reloc + syms + strings)


class TestSegmentExpansion(unittest.TestCase):
    def setUp(self) -> None:
        self.col = load_collection()

    def test_data_hole_fill_uses_gaps_from_data_start(self) -> None:
        # Root __DATA spans 0x580000..0x5c0000. Kernel/kept occupy 0x584000..0x5b0000 and 0x5b8000..0x5c0000,
        # leaving a 0x4000 hole at 0x580000..0x584000 (right at DATA_START) and a 0x8000 hole at 0x5b0000..0x5b8000.
        regions = {
            "__TEXT": (0x4000, 0x40000),
            "__TEXT_EXEC": (0x100000, 0x200000),
            "__DATA_CONST": (0x40000, 0x80000),
            "__DATA": (0x580000, 0x5c0000),
        }
        used = [(0x584000, 0x5b0000), (0x5b8000, 0x5c0000)]
        natives = [
            ("k1", {
                "__TEXT": (0x2000, 16, [{"name": "__const", "size": 0x1000, "flags": 0}]),
                "__TEXT_EXEC": (0x1000, 16),
                "__DATA_CONST": (0x1000, 16),
                "__DATA": (0x3000, 16),  # best-fit into 0x580000..0x584000 hole!
            }),
            ("k2", {
                "__TEXT": (0x2000, 16, [{"name": "__const", "size": 0x1000, "flags": 0}]),
                "__TEXT_EXEC": (0x1000, 16),
                "__DATA_CONST": (0x1000, 16),
                "__DATA": (0x6000, 16),  # best-fit into 0x5b0000..0x5b8000 hole!
            }),
        ]
        res = self.col.plan_native_segment_expansion(natives, regions, used, data_start=0x580000)
        self.assertEqual(res["overflow_roots"], {})
        self.assertEqual(res["overflow_floor"], 0x580000)
        self.assertEqual(res["plan"][("k1", "__DATA")][0], 0x580000)
        self.assertEqual(res["plan"][("k2", "__DATA")][0], 0x5b0000)

    def test_native_data_overflow_allocates_page_aligned_rw_root_below_data_start(self) -> None:
        regions = {
            "__TEXT": (0x4000, 0x40000),
            "__TEXT_EXEC": (0x100000, 0x200000),
            "__DATA_CONST": (0x40000, 0x80000),
            "__DATA": (0x580000, 0x584000),  # completely occupied
        }
        used = [(0x580000, 0x584000)]
        natives = [
            ("big_data", {
                "__TEXT": (0x2000, 16, [{"name": "__const", "size": 0x1000, "flags": 0}]),
                "__TEXT_EXEC": (0x1000, 16),
                "__DATA_CONST": (0x1000, 16),
                "__DATA": (0x5200, 16),
            }),
        ]
        res = self.col.plan_native_segment_expansion(natives, regions, used, data_start=0x580000)
        self.assertIn("__NATIVE_DATA", res["overflow_roots"])
        nd = res["overflow_roots"]["__NATIVE_DATA"]
        self.assertEqual(nd["size"], 0x8000)
        self.assertEqual(nd["start"], 0x578000)
        self.assertEqual(nd["start"] % PAGE, 0)
        self.assertEqual((nd["maxprot"], nd["initprot"]), (3, 3))
        self.assertEqual(res["overflow_floor"], 0x578000)
        self.assertEqual(res["plan"][("big_data", "__DATA")], (0x578000, 0x5200))

    def test_native_rodata_split_keeps_header_in_prelink_text_and_moves_ro_sections(self) -> None:
        # __PRELINK_TEXT only has 0x2000 free (enough for 0x1000 header, NOT enough for 0x18000 full __TEXT).
        regions = {
            "__TEXT": (0x4000, 0x6000),
            "__TEXT_EXEC": (0x100000, 0x200000),
            "__DATA_CONST": (0x40000, 0x80000),
            "__DATA": (0x580000, 0x590000),
        }
        used = []
        natives = [
            ("fw_kext", {
                "__TEXT": (0x18000, 16, [{"name": "__const", "size": 0x17000, "flags": 0}]),
                "__TEXT_EXEC": (0x1000, 16),
                "__DATA_CONST": (0x1000, 16),
                "__DATA": (0x1000, 16),
            }),
        ]
        res = self.col.plan_native_segment_expansion(natives, regions, used, data_start=0x580000)
        self.assertEqual(list(res["overflow_roots"]), ["__NATIVE_RODATA"])
        nr = res["overflow_roots"]["__NATIVE_RODATA"]
        self.assertEqual(nr["size"], 0x18000)
        self.assertEqual(nr["start"], 0x580000 - 0x18000)
        self.assertEqual(nr["start"] % PAGE, 0)
        self.assertEqual((nr["maxprot"], nr["initprot"]), (1, 1))
        self.assertEqual(res["overflow_floor"], nr["start"])
        hdr_ro, orig_size = res["plan"][("fw_kext", "__TEXT")]
        self.assertIsInstance(hdr_ro, tuple)
        self.assertEqual(hdr_ro, (0x4000, nr["start"]))
        self.assertEqual(orig_size, 0x18000)

    def test_simultaneous_rodata_and_data_overflow_strictly_ordered_and_disjoint(self) -> None:
        regions = {
            "__TEXT": (0x4000, 0x6000),
            "__TEXT_EXEC": (0x100000, 0x200000),
            "__DATA_CONST": (0x40000, 0x80000),
            "__DATA": (0x580000, 0x584000),
        }
        used = [(0x580000, 0x584000)]
        natives = [
            ("both_ov", {
                "__TEXT": (0x9000, 16, [{"name": "__const", "size": 0x8000, "flags": 0}]),
                "__TEXT_EXEC": (0x1000, 16),
                "__DATA_CONST": (0x1000, 16),
                "__DATA": (0x4800, 16),
            }),
        ]
        res = self.col.plan_native_segment_expansion(natives, regions, used, data_start=0x580000)
        self.assertEqual(list(res["overflow_roots"]), ["__NATIVE_RODATA", "__NATIVE_DATA"])
        nr = res["overflow_roots"]["__NATIVE_RODATA"]
        nd = res["overflow_roots"]["__NATIVE_DATA"]
        self.assertEqual(nd["start"] + nd["size"], 0x580000)
        self.assertEqual(nr["start"] + nr["size"], nd["start"])
        self.assertEqual(res["overflow_floor"], nr["start"])
        self.assertEqual((nr["maxprot"], nd["maxprot"]), (1, 3))

    def test_executable_text_section_refused_from_rodata_split(self) -> None:
        regions = {
            "__TEXT": (0x4000, 0x6000),
            "__TEXT_EXEC": (0x100000, 0x200000),
            "__DATA_CONST": (0x40000, 0x80000),
            "__DATA": (0x580000, 0x590000),
        }
        for flag in (0x80000000, 0x00000400):
            natives = [
                ("bad_exec", {
                    "__TEXT": (0x10000, 16, [{"name": "__evil", "size": 0x4000, "flags": flag}]),
                    "__TEXT_EXEC": (0x1000, 16),
                    "__DATA_CONST": (0x1000, 16),
                    "__DATA": (0x1000, 16),
                }),
            ]
            with self.assertRaisesRegex(ValueError, "Refusing to move executable __TEXT section"):
                self.col.plan_native_segment_expansion(natives, regions, [], data_start=0x580000)

    def test_kc_native_patched_rodata_split_end_to_end(self) -> None:
        patched_src = self.col.patch_kc_native_for_rodata_split(make_minimal_kc_native_source())
        ast.parse(patched_src)
        ns = {}
        exec(compile(patched_src, "kc_native_patched.py", "exec"), ns)

        with tempfile.TemporaryDirectory() as td:
            obj_ok = Path(td) / "ok.o"
            build_synthetic_object(obj_ok, ro_flags=0x2, ro_bytes=b"abc123\0\0" * 4)

            hdr_va = NEW_BASE + 0x4000
            ro_va = NEW_BASE + 0x560000
            exec_va = NEW_BASE + 0x100000
            dc_va = NEW_BASE + 0x40000
            data_va = NEW_BASE + 0x580000

            def alloc_split(seg, size, align):
                if seg == "__TEXT":
                    return (hdr_va, ro_va)
                return {"__TEXT_EXEC": exec_va, "__DATA_CONST": dc_va, "__DATA": data_va}[seg]

            linked = ns["link"]([str(obj_ok)], lambda _n: None, alloc_split, HDR, 0xd0, "_test_start", "_test_stop")
            segs = linked["segments"]
            self.assertEqual(segs["__TEXT"]["va"], hdr_va)
            self.assertEqual(len(segs["__TEXT"]["data"]), HDR)
            self.assertEqual(segs["__TEXT"]["sections"], [])
            self.assertIn("__NATIVE_RODATA", segs)
            self.assertEqual(segs["__NATIVE_RODATA"]["va"], ro_va)
            self.assertEqual(len(segs["__NATIVE_RODATA"]["data"]) % PAGE, 0)
            self.assertEqual(linked["symbols"]["_ro_sym"], ro_va + HDR)
            # ADRP in __TEXT_EXEC must point at the page of ro_va + HDR!
            adrp_word, = struct.unpack_from("<I", segs["__TEXT_EXEC"]["data"], 0)
            self.assertEqual(self.col._adrp_decode(adrp_word, exec_va), (ro_va + HDR) & ~0xfff)

            # Executable section inside __TEXT must fail closed in kc_native.link() as well.
            obj_bad = Path(td) / "bad.o"
            build_synthetic_object(obj_bad, ro_flags=0x80000400, ro_bytes=b"\x1f\x20\x03\xd5" * 4)
            with self.assertRaisesRegex(ns["LinkError"], "refusing to move executable __TEXT section"):
                ns["link"]([str(obj_bad)], lambda _n: None, alloc_split, HDR, 0xd0, "_test_start", "_test_stop")

    def test_kc_builder_keeps_data_anchored_at_prelink_data(self) -> None:
        """Regression test for Z43 L3 translation fault in [__BOOTDATA_end .. __PRELINK_DATA)."""
        src = (
            "    regions = {'__TEXT': (0, 1), '__DATA': (new_off(kernel.segment('__PRELINK_DATA')['va']), seg_end_of(kc, '__DATA', old_off))}\n"
            "    native_entries, native_commands = [], []\n"
            "        plan = {}\n"
            "        if placement == 'best-fit':\n"
            "            class Sized(Exception):\n"
            "                pass\n\n"
            "            sizes = {}\n"
            "            for spec in natives:\n"
            "                got = sizes[id(spec)] = {}\n\n"
            "                def measure(segment, size, align, got=got):\n"
            "                    got[segment] = (size, align)\n"
            "                    if len(got) == len(kc_native.SEGMENT_ORDER):\n"
            "                        raise Sized()\n"
            "                    return NEW_BASE\n\n"
            "                try:\n"
            "                    kc_native.link(json.loads(Path(spec['objects']).read_text()), lambda name: None, measure, NATIVE_HEADER_RESERVE, 0xd0,\n"
            "                                   spec['start'], spec['stop'])\n"
            "                except Sized:\n"
            "                    pass\n"
            "                except kc_native.LinkError as problem:\n"
            "                    raise SystemExit(f'{spec[\"bundle\"]}: {problem}')\n"
            "            taken = list(used)\n"
            "            for segment in kc_native.SEGMENT_ORDER:\n"
            "                for _, spec in sorted(enumerate(natives), key=lambda item: (-sizes[id(item[1])][segment][0], item[0])):\n"
            "                    size, align = sizes[id(spec)][segment]\n"
            "                    best = None\n"
            "                    for start, end in gaps_of(segment, taken):\n"
            "                        at = (start + align - 1) // align * align\n"
            "                        if at + size <= end and (best is None or end - at < best[0]):\n"
            "                            best = (end - at, at)\n"
            "                    if best is None:\n"
            "                        raise SystemExit(f'{spec[\"bundle\"]}: no room for its {size:#x}-byte native {segment} ({room(segment, taken)})')\n"
            "                    plan[(id(spec), segment)] = (best[1], size)\n"
            "                    taken.append((best[1], best[1] + size))\n\n"
            "        def allocate(segment, size, align):\n"
            "            if (id(current), segment) in plan:\n"
            "                at, planned = plan[(id(current), segment)]\n"
            "                if size != planned:\n"
            "                    raise SystemExit(f'{current[\"bundle\"]}: its {segment} is {size:#x} bytes, the dry link gave {planned:#x}')\n"
            "                used.append((at, at + size))\n"
            "                return NEW_BASE + at\n"
            "            low, high = regions[segment]\n"
            "            cursor = low\n"
            "            for start, end in sorted(used):\n"
            "                if end <= cursor:\n"
            "                    continue\n"
            "                if start >= cursor + size:\n"
            "                    break\n"
            "                cursor = (max(cursor, end) + align - 1) // align * align\n"
            "            if cursor + size > high:\n"
            "                raise SystemExit(f'{current[\"bundle\"]}: no room for its {size:#x}-byte native {segment} ({room(segment, used)})')\n"
            "            used.append((cursor, cursor + size))\n"
            "            return NEW_BASE + cursor\n"
            "    if info_start + info_size > data_start:\n"
            "        raise SystemExit('pruned prelink info does not fit before __DATA')\n"
            "    image[info_start:info_start + len(blob)] = blob\n"
            "    data_end = seg_end['__DATA']\n"
            "    top += [('__PRELINK_INFO', info_start, info_size), ('__DATA', data_start, data_end - data_start)]\n"
            "    order = ['__TEXT', '__PRELINK_TEXT', '__DATA_CONST', '__TEXT_EXEC', '__PRELINK_INFO', '__DATA', '__LINKEDIT']\n"
            "    layout = {name: (start, size) for name, start, size in top}\n"
            "    per_seg = {}\n"
            "    for va, (target, auth, diversity, addr_div, key) in sites.items():\n"
            "        flat = new_off(va)\n"
            "        for name in ('__DATA_CONST', '__DATA'):\n"
            "            start, size = layout[name]\n"
            "            if start <= flat < start + size:\n"
            "                per_seg.setdefault(name, {})[flat] = (target, auth, diversity, addr_div, key)\n"
            "                break\n"
            "        else:\n"
            "            raise SystemExit(f'pointer at {va:#x} is outside __DATA_CONST/__DATA')\n"
            "            else:\n"
            "                start, size = layout[name]\n"
            "                raw = segment_command(name, NEW_BASE + start, size, start, size, raw)\n"
            "                raw = patch_sections(raw, lambda sec: dict(sec, addr=sec['addr'] + shift, size=info_size if name == '__PRELINK_INFO' else sec['size']))\n"
            "    prot = {'__TEXT': 1, '__TEXT_EXEC': 5, '__DATA': 3, '__DATA_CONST': 3}\n"
            "    commands = []\n"
            "    for name in ('__TEXT', '__TEXT_EXEC', '__DATA', '__DATA_CONST'):\n"
            "        seg = segs[name]\n"
        )
        patched = self.col.patch_kc_builder_for_segment_expansion(src)
        self.assertIn("'__DATA': (new_off(kernel.segment('__PRELINK_DATA')['va']), seg_end_of(kc, '__DATA', old_off))}", patched)
        self.assertNotIn("'__DATA': (DATA_START,", patched)


if __name__ == "__main__":
    unittest.main()
