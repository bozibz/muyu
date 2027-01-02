#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline unit tests for collection.py:evict() segment relocation."""
from __future__ import annotations

import importlib.util
from pathlib import Path
import struct
import sys
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[2]
COLLECTION_PY = REPO / "tools/build-support/collection.py"
KEEP_TXT = REPO / "kernel/config/desktop-kc-keep.txt"

PAGE = 0x4000
BASE = 0xfffffe0007004000
LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x2
LC_FUNCTION_STARTS = 0x26
LC_CHAINED_FIXUPS = 0x80000034
LC_FILESET_ENTRY = 0x80000035
CHAINED_PTR_64_KERNEL_CACHE = 8


def load_collection():
    spec = importlib.util.spec_from_file_location("collection_under_test", COLLECTION_PY)
    module = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(module)
    return module


class MiniKernelcache:
    """Minimal read-only MH_FILESET parser matching builder/scripts/fileset_kc.py."""

    def __init__(self, data: bytes):
        self.data = data
        magic, _cpu, sub, kind, count, _size = struct.unpack_from("<6I", data, 0)
        if (magic, kind) != (0xfeedfacf, 12):
            raise ValueError("not an MH_FILESET kernelcache")
        self.subtype = sub
        self.entries: dict[str, dict[str, int]] = {}
        self.segments: list[dict] = []
        self.fixups_cmd = None
        offset = 32
        for _ in range(count):
            cmd, length = struct.unpack_from("<II", data, offset)
            if cmd == LC_FILESET_ENTRY:
                va, fileoff, name_at = struct.unpack_from("<QQI", data, offset + 8)
                name = data[offset + name_at:offset + length].split(b"\0")[0].decode()
                self.entries[name] = {"va": va, "fileoff": fileoff}
            elif cmd == LC_SEGMENT_64:
                self.segments.append(self.segment(offset))
            elif cmd == LC_CHAINED_FIXUPS:
                self.fixups_cmd = struct.unpack_from("<II", data, offset + 8)
            offset += length
        self.base = min(s["va"] for s in self.segments if s["name"] == "__TEXT")

    def segment(self, offset: int) -> dict:
        name, va, size, fileoff, filesize, maxprot, initprot, nsects, _flags = struct.unpack_from(
            "<16s4Q4I", self.data, offset + 8
        )
        sections = []
        for idx in range(nsects):
            at = offset + 72 + idx * 80
            sname, sseg, sva, ssize, sfileoff = struct.unpack_from("<16s16sQQI", self.data, at)
            sections.append(
                {
                    "name": sname.split(b"\0")[0].decode(),
                    "segment": sseg.split(b"\0")[0].decode(),
                    "va": sva,
                    "size": ssize,
                    "fileoff": sfileoff,
                    "command_offset": at,
                }
            )
        return {
            "name": name.split(b"\0")[0].decode(),
            "va": va,
            "size": size,
            "fileoff": fileoff,
            "filesize": filesize,
            "maxprot": maxprot,
            "initprot": initprot,
            "sections": sections,
            "command_offset": offset,
        }

    def macho(self, name: str) -> dict:
        entry = self.entries[name]
        at = entry["fileoff"]
        _magic, _cpu, _sub, kind, count, _size = struct.unpack_from("<6I", self.data, at)
        result = {
            "name": name,
            "header_at": at,
            "header_va": entry["va"],
            "kind": kind,
            "segments": [],
            "symtab": None,
        }
        offset = at + 32
        for _ in range(count):
            cmd, length = struct.unpack_from("<II", self.data, offset)
            if cmd == LC_SEGMENT_64:
                result["segments"].append(self.segment(offset))
            elif cmd == LC_SYMTAB:
                result["symtab"] = struct.unpack_from("<4I", self.data, offset + 8)
            offset += length
        return result

    def symbols(self, macho: dict) -> list[tuple]:
        if macho["symtab"] is None:
            return []
        symoff, count, stroff, strsize = macho["symtab"]
        strings = self.data[stroff:stroff + strsize]
        out = []
        for idx in range(count):
            strx, kind, sect, desc, value = struct.unpack_from("<IBBHQ", self.data, symoff + idx * 16)
            end = strings.find(b"\0", strx)
            out.append((strings[strx:end].decode(errors="replace"), kind, sect, desc, value))
        return out

    def file_offset(self, va: int, length: int = 1) -> int:
        for segment in self.segments:
            if segment["va"] <= va and va + length <= segment["va"] + segment["filesize"]:
                return segment["fileoff"] + va - segment["va"]
        raise ValueError(f"unbacked address {va:#x}")

    def chained_sites(self):
        if self.fixups_cmd is None:
            return
        dataoff, datasize = self.fixups_cmd
        blob = self.data[dataoff:dataoff + datasize]
        _, starts_offset = struct.unpack_from("<II", blob, 0)
        count, = struct.unpack_from("<I", blob, starts_offset)
        offsets = struct.unpack_from(f"<{count}I", blob, starts_offset + 4)
        for rel in offsets:
            if not rel:
                continue
            _, page_size, fmt, segment_offset, _, pages = struct.unpack_from(
                "<IHHQIH", blob, starts_offset + rel
            )
            if fmt != CHAINED_PTR_64_KERNEL_CACHE:
                raise ValueError(f"unsupported format {fmt}")
            starts = struct.unpack_from(f"<{pages}H", blob, starts_offset + rel + 22)
            segment = next(s for s in self.segments if s["fileoff"] == segment_offset)
            for page, start in enumerate(starts):
                if start == 0xffff:
                    continue
                location = segment_offset + page * page_size + start
                while True:
                    value, = struct.unpack_from("<Q", self.data, location)
                    target = self.base + (value & 0x3fffffff)
                    yield (
                        segment["va"] + (location - segment_offset),
                        value,
                        target,
                        bool(value >> 63),
                        (value >> 32) & 0xffff,
                        bool((value >> 48) & 1),
                        (value >> 49) & 3,
                    )
                    step = (value >> 51) & 0xfff
                    if not step:
                        break
                    location += step * 4


class FakeFilesetModule:
    Kernelcache = MiniKernelcache


def encode_adrp(rd: int, pc: int, target_page: int) -> int:
    diff = target_page - (pc & ~0xfff)
    assert diff % 0x1000 == 0
    imm = diff >> 12
    assert -(1 << 20) <= imm < (1 << 20)
    immlo = imm & 0x3
    immhi = (imm >> 2) & 0x7ffff
    return 0x90000000 | (immlo << 29) | (immhi << 5) | (rd & 0x1f)


def encode_uleb128(values: list[int]) -> bytes:
    out = bytearray()
    for val in values:
        while True:
            b = val & 0x7f
            val >>= 7
            if val:
                out.append(b | 0x80)
            else:
                out.append(b)
                break
    out.append(0)
    return bytes(out)


def decode_uleb128(blob: bytes) -> list[int]:
    vals = []
    idx = 0
    while idx < len(blob):
        res, shift = 0, 0
        while True:
            b = blob[idx]
            idx += 1
            res |= (b & 0x7f) << shift
            if not (b & 0x80):
                break
            shift += 7
        if res == 0:
            break
        vals.append(res)
    return vals


def pack_seg_cmd(name: str, vmaddr: int, vmsize: int, fileoff: int, filesize: int, sections=()) -> bytes:
    body = b""
    for sname, sva, ssize, sfileoff, sflags in sections:
        body += struct.pack(
            "<16s16s2Q8I",
            sname.encode().ljust(16, b"\0"),
            name.encode().ljust(16, b"\0"),
            sva,
            ssize,
            sfileoff,
            2,
            0,
            0,
            sflags,
            0,
            0,
            0,
        )
    return struct.pack(
        "<II16s4Q4I",
        LC_SEGMENT_64,
        72 + len(body),
        name.encode().ljust(16, b"\0"),
        vmaddr,
        vmsize,
        fileoff,
        filesize,
        5,
        5,
        len(sections),
        0,
    ) + body


def pack_fileset_entry(name: str, vmaddr: int, fileoff: int) -> bytes:
    body = struct.pack("<QQI4x", vmaddr, fileoff, 32) + name.encode() + b"\0"
    length = (8 + len(body) + 7) & ~7
    return struct.pack("<II", LC_FILESET_ENTRY, length) + body + bytes(length - 8 - len(body))


def build_synthetic_kc(
    *,
    kext_entries: list[dict],
    chained_ptrs: list[tuple[int, int, bool, int, bool, int]],
    total_size: int = 0x100000,
    text_exec_off: int = 0x20000,
    text_exec_size: int = 0x80000,
    data_off: int = 0xa0000,
    data_size: int = 0x20000,
    linkedit_off: int = 0xc0000,
) -> bytes:
    """Construct a valid synthetic MH_FILESET kernelcache for unit testing.

    Layout:
      0x00000 - 0x04000 : top-level header (__TEXT)
      0x04000 - 0x20000 : entry headers (__TEXT)
      text_exec_off..   : __TEXT_EXEC
      data_off..        : __DATA
      linkedit_off..    : __LINKEDIT (symtabs, string tables, function starts, chained fixups)
    """
    image = bytearray(total_size)
    link_cursor = linkedit_off

    def alloc_linkedit(blob: bytes, align: int = 8) -> int:
        nonlocal link_cursor
        link_cursor = (link_cursor + align - 1) & ~(align - 1)
        at = link_cursor
        end = at + len(blob)
        if end > len(image):
            image.extend(bytes(end - len(image)))
        image[at:end] = blob
        link_cursor = end
        return at

    entry_cmds = []
    for entry in kext_entries:
        name = entry["name"]
        hdr_off = entry["header_off"]
        hdr_va = BASE + hdr_off
        entry_cmds.append(pack_fileset_entry(name, hdr_va, hdr_off))

        cmds = []
        for seg_name, seg_off, seg_size, sections in entry.get("segments", ()):
            seg_va = BASE + seg_off
            sec_list = []
            for sname, s_rel, ssize, sflags in sections:
                sva = seg_va + s_rel
                sfo = 0 if (sflags & 0xff) == 1 else (seg_off + s_rel)
                sec_list.append((sname, sva, ssize, sfo, sflags))
            cmds.append(pack_seg_cmd(seg_name, seg_va, seg_size, seg_off, seg_size, sec_list))
            if "payload" in entry and seg_name in entry["payload"]:
                payload = entry["payload"][seg_name]
                image[seg_off:seg_off + len(payload)] = payload

        syms = entry.get("symbols", ())
        if syms:
            strtab = bytearray(b"\0")
            sym_blob = bytearray()
            for sname, kind, sect, desc, val in syms:
                strx = len(strtab)
                strtab.extend(sname.encode() + b"\0")
                sym_blob.extend(struct.pack("<IBBHQ", strx, kind, sect, desc, val))
            symoff = alloc_linkedit(bytes(sym_blob), 8)
            stroff = alloc_linkedit(bytes(strtab), 4)
            cmds.append(struct.pack("<IIIIII", LC_SYMTAB, 24, symoff, len(syms), stroff, len(strtab)))

        fs_addrs = entry.get("func_starts")
        if fs_addrs:
            deltas = []
            prev = hdr_va
            for addr in fs_addrs:
                deltas.append(addr - prev)
                prev = addr
            encoded = encode_uleb128(deltas)
            slot_size = entry.get("func_starts_slot_size", len(encoded))
            padded = encoded + bytes(max(0, slot_size - len(encoded)))
            fsoff = alloc_linkedit(padded, 8)
            cmds.append(struct.pack("<IIII", LC_FUNCTION_STARTS, 16, fsoff, slot_size))

        body = b"".join(cmds)
        hdr = struct.pack(
            "<8I",
            0xfeedfacf,
            0x100000c,
            0xc0000002,
            2 if name == "com.apple.kernel" else 11,
            len(cmds),
            len(body),
            0,
            0,
        )
        image[hdr_off:hdr_off + len(hdr) + len(body)] = hdr + body

    # Encode format-8 chained pointers inside __DATA.
    pages = data_size // PAGE
    page_starts = [0xffff] * pages
    per_page: dict[int, list[tuple]] = {}
    for site_va, target_va, auth, div, addr_div, key in chained_ptrs:
        flat = site_va - BASE
        assert data_off <= flat < data_off + data_size
        per_page.setdefault((flat - data_off) // PAGE, []).append(
            (flat, target_va - BASE, auth, div, addr_div, key)
        )
    for page, items in per_page.items():
        items.sort()
        page_starts[page] = (items[0][0] - data_off) % PAGE
        for idx, (flat, rel_target, auth, div, addr_div, key) in enumerate(items):
            step = 0
            if idx + 1 < len(items):
                delta = items[idx + 1][0] - flat
                assert delta % 4 == 0 and delta // 4 <= 0xfff
                step = delta // 4
            val = (rel_target & 0x3fffffff) | (step << 51)
            if auth:
                val |= (div << 32) | (int(addr_div) << 48) | (key << 49) | (1 << 63)
            struct.pack_into("<Q", image, flat, val)

    seg_starts = struct.pack("<IHHQIH", 22 + 2 * pages, PAGE, CHAINED_PTR_64_KERNEL_CACHE, data_off, 0, pages)
    seg_starts += struct.pack(f"<{pages}H", *page_starts)
    # 4 top-level segments: __TEXT (0), __TEXT_EXEC (1), __DATA (2), __LINKEDIT (3)
    offsets = [0, 0, 4 + 4 * 4, 0]
    starts_in_image = struct.pack("<I4I", 4, *offsets) + seg_starts
    fixups_blob = struct.pack("<7I", 0, 28, 28 + len(starts_in_image), 28 + len(starts_in_image), 0, 1, 0)
    fixups_blob += starts_in_image + bytes(8)
    fixups_off = alloc_linkedit(fixups_blob, 8)
    linkedit_end = (link_cursor + PAGE - 1) & ~(PAGE - 1)
    if linkedit_end > len(image):
        image.extend(bytes(linkedit_end - len(image)))

    top_cmds = [
        pack_seg_cmd("__TEXT", BASE, text_exec_off, 0, text_exec_off),
        pack_seg_cmd("__TEXT_EXEC", BASE + text_exec_off, text_exec_size, text_exec_off, text_exec_size),
        pack_seg_cmd("__DATA", BASE + data_off, data_size, data_off, data_size),
        pack_seg_cmd("__LINKEDIT", BASE + linkedit_off, linkedit_end - linkedit_off, linkedit_off, linkedit_end - linkedit_off),
        struct.pack("<IIII", LC_CHAINED_FIXUPS, 16, fixups_off, len(fixups_blob)),
        *entry_cmds,
    ]
    top_body = b"".join(top_cmds)
    top_hdr = struct.pack("<8I", 0xfeedfacf, 0x100000c, 0xc0000002, 12, len(top_cmds), len(top_body), 0, 0)
    assert 32 + len(top_body) <= PAGE
    image[0:len(top_hdr) + len(top_body)] = top_hdr + top_body
    return bytes(image)


class TestEviction(unittest.TestCase):
    def setUp(self) -> None:
        self.col = load_collection()

    def _standard_kernel_entry(self, *, sysctl_off: int = 0x20100, page_shift_off: int = 0xa0100) -> dict:
        return {
            "name": "com.apple.kernel",
            "header_off": 0x4000,
            "segments": [
                ("__TEXT_EXEC", 0x20000, 0x4000, [("__text", 0, 0x4000, 0x80000400)]),
            ],
            "symbols": [
                ("_sysctlbyname", 0x0f, 1, 0, BASE + sysctl_off),
                ("_PAGE_SHIFT_CONST", 0x0f, 1, 0, BASE + page_shift_off),
            ],
        }

    def test_no_overlap_is_noop(self) -> None:
        raw = build_synthetic_kc(
            kext_entries=[
                self._standard_kernel_entry(),
                {
                    "name": "com.apple.test.clean",
                    "header_off": 0x5000,
                    "segments": [("__TEXT_EXEC", 0x30000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                },
            ],
            chained_ptrs=[],
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "kc.bin"
            p.write_bytes(raw)
            moves = self.col.evict(p, (BASE + 0x70000, BASE + 0x90000), {"com.apple.test.clean"}, fileset_kc=FakeFilesetModule)
            self.assertEqual(moves, [])
            self.assertEqual(p.read_bytes(), raw)

            out = Path(td) / "out.bin"
            moves2 = self.col.evict(
                p, (BASE + 0x70000, BASE + 0x90000), {"com.apple.test.clean"}, fileset_kc=FakeFilesetModule, out_path=out
            )
            self.assertEqual(moves2, [])
            self.assertEqual(out.read_bytes(), raw)

    def test_relocates_with_same_page_offset_and_updates_metadata(self) -> None:
        # Victim kext __TEXT_EXEC at offset 0x70f00 (page offset 0xf00), size 0x2200.
        # Gap left by pruned kext at 0x30000..0x38000 (best fit!) and larger gap at 0x40000..0x60000.
        old_off = 0x70f00
        old_va = BASE + old_off
        size = 0x2200
        text_target_page = BASE + 0x8000  # unmoved __TEXT page
        self_boundary_page = old_va & ~0xfff
        self_inner_page = (old_va + 0x1000) & ~0xfff

        payload = bytearray(size)
        # Instruction 0: ADRP to unmoved __TEXT page (negative delta)
        struct.pack_into("<I", payload, 0, encode_adrp(0, old_va, text_target_page))
        # Instruction 1: ADRP to unmoved __DATA page (positive delta)
        data_target_page = BASE + 0xa4000
        struct.pack_into("<I", payload, 4, encode_adrp(1, old_va + 4, data_target_page))
        # Instruction 2: ADRP to own boundary page (MUST stay invariant)
        struct.pack_into("<I", payload, 8, encode_adrp(2, old_va + 8, self_boundary_page))
        # Instruction 3: ADRP to own interior page (MUST stay invariant)
        struct.pack_into("<I", payload, 12, encode_adrp(3, old_va + 12, self_inner_page))
        # Instruction 4: NOP
        struct.pack_into("<I", payload, 16, 0xd503201f)

        sandbox_slot_va = BASE + 0xa0200
        amfi_slot_va = BASE + 0xa4200
        victim_ptr_va = BASE + 0xa8200
        unmoved_ptr_va = BASE + 0xa8208

        raw = build_synthetic_kc(
            kext_entries=[
                self._standard_kernel_entry(),
                {
                    "name": self.col.SANDBOX,
                    "header_off": 0x5000,
                    "segments": [("__DATA", 0xa0000, 0x4000, [("__got", 0x200, 8, 0)])],
                },
                {
                    "name": self.col.AMFI,
                    "header_off": 0x6000,
                    "segments": [("__DATA", 0xa4000, 0x4000, [("__got", 0x200, 8, 0)])],
                },
                {
                    "name": "com.apple.test.keeper",
                    "header_off": 0x7000,
                    "segments": [("__TEXT_EXEC", 0x24000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                },
                {
                    "name": "com.apple.test.victim",
                    "header_off": 0x8000,
                    "segments": [
                        (
                            "__TEXT_EXEC",
                            old_off,
                            size,
                            [
                                ("__text", 0, 0x2000, 0x80000400),
                                ("__zerofill", 0x2000, 0x200, 0x1),
                            ],
                        ),
                        ("__DATA", 0xa8000, 0x4000, [("__data", 0x200, 0x10, 0)]),
                    ],
                    "payload": {"__TEXT_EXEC": bytes(payload)},
                    "symbols": [
                        ("_victim_start", 0x0f, 1, 0, old_va),
                        ("_victim_mid", 0x0e, 1, 0, old_va + 0x100),
                        ("_outside_sym", 0x0f, 2, 0, BASE + 0xa8200),
                        ("_undef_sym", 0x01, 0, 0, 0),
                        ("_stab_sym", 0x24, 1, 0, old_va + 0x10),
                    ],
                    "func_starts": [old_va, old_va + 0x40, old_va + 0x1000],
                    "func_starts_slot_size": 32,
                },
            ],
            chained_ptrs=[
                (sandbox_slot_va, BASE + 0x20100, False, 0, False, 0),
                (amfi_slot_va, BASE + 0xa0100, False, 0, False, 0),
                (victim_ptr_va, old_va + 0x40, True, 0xbeef, True, 2),
                (unmoved_ptr_va, BASE + 0x24010, False, 0, False, 0),
            ],
        )

        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "kc.bin"
            p.write_bytes(raw)
            before_kc = MiniKernelcache(raw)
            before_sandbox_raw, = struct.unpack_from("<Q", raw, before_kc.file_offset(sandbox_slot_va, 8))
            before_amfi_raw, = struct.unpack_from("<Q", raw, before_kc.file_offset(amfi_slot_va, 8))

            moves = self.col.evict(
                p,
                (BASE + 0x60000, BASE + 0x90000),
                {self.col.SANDBOX, self.col.AMFI, "com.apple.test.keeper", "com.apple.test.victim"},
                fileset_kc=FakeFilesetModule,
            )
            self.assertEqual(len(moves), 1)
            bundle, m_old, m_new, m_size = moves[0]
            self.assertEqual((bundle, m_old, m_size), ("com.apple.test.victim", old_va, size))
            self.assertEqual(m_new % PAGE, old_va % PAGE)
            delta = m_new - m_old

            after_raw = p.read_bytes()
            after_kc = MiniKernelcache(after_raw)

            # Old region zeroed.
            self.assertEqual(after_raw[old_off:old_off + size], bytes(size))

            # Segment & section headers updated cleanly.
            vm = after_kc.macho("com.apple.test.victim")
            exec_seg = next(s for s in vm["segments"] if s["name"] == "__TEXT_EXEC")
            self.assertEqual(exec_seg["va"], m_new)
            self.assertEqual(exec_seg["fileoff"], m_new - BASE)
            self.assertEqual(exec_seg["sections"][0]["va"], m_new)
            self.assertEqual(exec_seg["sections"][0]["fileoff"], m_new - BASE)
            self.assertEqual(exec_seg["sections"][1]["va"], m_new + 0x2000)
            self.assertEqual(exec_seg["sections"][1]["fileoff"], 0)  # zerofill stays 0

            # ADRP verification.
            new_off = m_new - BASE
            w0, w1, w2, w3, w4 = struct.unpack_from("<5I", after_raw, new_off)
            self.assertEqual(self.col._adrp_decode(w0, m_new), text_target_page)
            self.assertEqual(self.col._adrp_decode(w1, m_new + 4), data_target_page)
            self.assertEqual(self.col._adrp_decode(w2, m_new + 8), self_boundary_page + delta)
            self.assertEqual(self.col._adrp_decode(w3, m_new + 12), self_inner_page + delta)
            self.assertEqual(w4, 0xd503201f)

            # Symtab verification.
            syms = {s[0]: s[4] for s in after_kc.symbols(vm)}
            self.assertEqual(syms["_victim_start"], old_va + delta)
            self.assertEqual(syms["_victim_mid"], old_va + 0x100 + delta)
            self.assertEqual(syms["_outside_sym"], BASE + 0xa8200)
            self.assertEqual(syms["_undef_sym"], 0)
            self.assertEqual(syms["_stab_sym"], old_va + 0x10)

            # LC_FUNCTION_STARTS verification.
            hdr_at = vm["header_at"]
            ncmds, = struct.unpack_from("<I", after_raw, hdr_at + 16)
            off = hdr_at + 32
            fs_addrs = None
            for _ in range(ncmds):
                cmd, clen = struct.unpack_from("<II", after_raw, off)
                if cmd == LC_FUNCTION_STARTS:
                    fso, fss = struct.unpack_from("<II", after_raw, off + 8)
                    cur = vm["header_va"]
                    fs_addrs = []
                    for d in decode_uleb128(after_raw[fso:fso + fss]):
                        cur += d
                        fs_addrs.append(cur)
                off += clen
            self.assertEqual(fs_addrs, [m_new, m_new + 0x40, m_new + 0x1000])

            # Chained pointers verification (auth/div/addr_div/key preserved).
            sites = {s[0]: s for s in after_kc.chained_sites()}
            self.assertEqual(sites[victim_ptr_va][2], old_va + 0x40 + delta)
            self.assertEqual(sites[victim_ptr_va][3:], (True, 0xbeef, True, 2))
            self.assertEqual(sites[unmoved_ptr_va][2], BASE + 0x24010)

            # Protected slots untouched byte-for-byte.
            after_sandbox_raw, = struct.unpack_from("<Q", after_raw, after_kc.file_offset(sandbox_slot_va, 8))
            after_amfi_raw, = struct.unpack_from("<Q", after_raw, after_kc.file_offset(amfi_slot_va, 8))
            self.assertEqual(after_sandbox_raw, before_sandbox_raw)
            self.assertEqual(after_amfi_raw, before_amfi_raw)
            self.assertEqual(self.col.sandbox_sysctlbyname_slot(after_kc), sandbox_slot_va)
            self.assertEqual(self.col.amfi_page_shift_slot(after_kc), amfi_slot_va)

    def test_best_fit_hole_selection_and_same_page_offset(self) -> None:
        # Gap 1: 0x20000..0x28000 (size 0x8000)
        # Gap 2: 0x2c000..0x40000 (size 0x14000)
        # Gap 3: 0x44000..0x47000 (size 0x3000 - fits aligned 0x44000? NO, page_off=0x2500 -> 0x46500+0x1000>0x47000!)
        occupied = [(0x28000, 0x2c000), (0x40000, 0x44000), (0x47000, 0x60000)]
        evictions = [("com.apple.test.a", 0x82500, 0x1000)]
        placed = self.col._choose_exec_holes(evictions, 0x20000, 0x60000, occupied, PAGE)
        self.assertEqual(placed["com.apple.test.a"], 0x22500)

    def test_no_valid_same_page_offset_hole_fails_closed(self) -> None:
        # Gap 0x20000..0x26000 (0x6000 bytes), but required page_off=0x3500 -> aligned=0x23500,
        # 0x23500 + 0x3000 = 0x26500 > 0x26000!
        raw = build_synthetic_kc(
            kext_entries=[
                self._standard_kernel_entry(),
                {
                    "name": "com.apple.test.victim",
                    "header_off": 0x5000,
                    "segments": [("__TEXT_EXEC", 0x73500, 0x3000, [("__text", 0, 0x3000, 0x80000400)])],
                },
            ],
            chained_ptrs=[],
            text_exec_off=0x20000,
            text_exec_size=0x60000,
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "kc.bin"
            p.write_bytes(raw)
            with self.assertRaisesRegex(ValueError, "no same-page-offset hole"):
                self.col.evict(
                    p, (BASE + 0x26000, BASE + 0x80000), {"com.apple.test.victim"}, fileset_kc=FakeFilesetModule
                )

    def test_adrp_encode_positive_negative_and_out_of_range(self) -> None:
        base_word = 0x90000005  # adrp x5, #0
        pc = 0xfffffe0008000000
        # Max positive (+0xfffff pages)
        pos_target = pc + (0xfffff << 12)
        enc_pos = self.col._adrp_encode(base_word, pc, pos_target)
        self.assertEqual(self.col._adrp_decode(enc_pos, pc), pos_target)
        self.assertEqual(enc_pos & 0x1f, 5)
        # Max negative (-0x100000 pages)
        neg_target = pc - (0x100000 << 12)
        enc_neg = self.col._adrp_encode(base_word, pc, neg_target)
        self.assertEqual(self.col._adrp_decode(enc_neg, pc), neg_target)
        self.assertEqual(enc_neg & 0x1f, 5)
        # Out of range positive & negative fail closed
        with self.assertRaisesRegex(ValueError, "signed 21-bit"):
            self.col._adrp_encode(base_word, pc, pc + (0x100000 << 12))
        with self.assertRaisesRegex(ValueError, "signed 21-bit"):
            self.col._adrp_encode(base_word, pc, pc - (0x100001 << 12))

    def test_cross_evicted_adrp_rewrites_to_other_moved_segment(self) -> None:
        img = bytearray(8)
        target_other_page = BASE + 0x80000
        old_a = BASE + 0x70000
        new_a = BASE + 0x30000
        other_old = BASE + 0x80000
        other_new = BASE + 0x44000  # distinct delta from A so ADRP immediate must change
        struct.pack_into("<I", img, 0, encode_adrp(9, old_a, target_other_page))
        moved = [(old_a, old_a + 0x4000, new_a - old_a), (other_old, other_old + 0x4000, other_new - other_old)]
        count = self.col._rewrite_adrp(img, 0, 4, old_a, new_a, moved)
        self.assertEqual(count, 1)
        rewritten, = struct.unpack_from("<I", img, 0)
        self.assertEqual(self.col._adrp_decode(rewritten, new_a), other_new)

    def test_clobbering_sandbox_or_amfi_slot_fails_closed(self) -> None:
        for protected_name, bundle, slot_off, target_off in (
            ("sandbox_sysctlbyname_slot", self.col.SANDBOX, 0xa0200, 0x70100),
            ("amfi_page_shift_slot", self.col.AMFI, 0xa4200, 0x70100),
        ):
            with self.subTest(protected=protected_name):
                kernel_syms = (
                    [("_sysctlbyname", 0x0f, 1, 0, BASE + target_off)]
                    if protected_name == "sandbox_sysctlbyname_slot"
                    else [("_PAGE_SHIFT_CONST", 0x0f, 1, 0, BASE + target_off)]
                )
                raw = build_synthetic_kc(
                    kext_entries=[
                        {
                            "name": "com.apple.kernel",
                            "header_off": 0x4000,
                            "segments": [("__TEXT_EXEC", 0x20000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                            "symbols": kernel_syms,
                        },
                        {
                            "name": bundle,
                            "header_off": 0x5000,
                            "segments": [("__DATA", slot_off & ~0x3fff, 0x4000, [("__got", slot_off & 0x3fff, 8, 0)])],
                        },
                        {
                            "name": "com.apple.test.victim",
                            "header_off": 0x6000,
                            "segments": [("__TEXT_EXEC", 0x70000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                        },
                    ],
                    chained_ptrs=[(BASE + slot_off, BASE + target_off, False, 0, False, 0)],
                )
                with tempfile.TemporaryDirectory() as td:
                    p = Path(td) / "kc.bin"
                    p.write_bytes(raw)
                    with self.assertRaisesRegex(ValueError, protected_name):
                        self.col.evict(
                            p,
                            (BASE + 0x70000, BASE + 0x80000),
                            {bundle, "com.apple.test.victim"},
                            fileset_kc=FakeFilesetModule,
                        )

    def test_chained_pointer_site_inside_moved_exec_fails_closed(self) -> None:
        # Place a chained pointer inside __TEXT_EXEC (invalid to relocate since page-starts table assumes static VA).
        raw = build_synthetic_kc(
            kext_entries=[
                self._standard_kernel_entry(),
                {
                    "name": "com.apple.test.victim",
                    "header_off": 0x5000,
                    "segments": [("__TEXT_EXEC", 0xa0000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                },
            ],
            chained_ptrs=[(BASE + 0xa0010, BASE + 0x20100, False, 0, False, 0)],
            text_exec_off=0x20000,
            text_exec_size=0x90000,
            data_off=0xa0000,
            data_size=0x20000,
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "kc.bin"
            p.write_bytes(raw)
            with self.assertRaisesRegex(ValueError, "chained pointer site .* lies inside moved __TEXT_EXEC"):
                self.col.evict(
                    p, (BASE + 0xa0000, BASE + 0xa4000), {"com.apple.test.victim"}, fileset_kc=FakeFilesetModule
                )

    def test_cross_evicted_chained_pointer_site_fails_closed(self) -> None:
        # Regression test: moved kext B contains a chained pointer targeting moved kext A
        # (where A appears before B in moved_ranges). Must fail closed instead of rewriting
        # into B's zeroed old region and breaking out of the loop early.
        raw = build_synthetic_kc(
            kext_entries=[
                self._standard_kernel_entry(),
                {
                    "name": "com.apple.test.a",
                    "header_off": 0x5000,
                    "segments": [("__TEXT_EXEC", 0x98000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                },
                {
                    "name": "com.apple.test.b",
                    "header_off": 0x6000,
                    "segments": [("__TEXT_EXEC", 0xa0000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                },
            ],
            chained_ptrs=[(BASE + 0xa0010, BASE + 0x98020, False, 0, False, 0)],
            text_exec_off=0x20000,
            text_exec_size=0x90000,
            data_off=0xa0000,
            data_size=0x20000,
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "kc.bin"
            p.write_bytes(raw)
            with self.assertRaisesRegex(ValueError, "chained pointer site .* lies inside moved __TEXT_EXEC"):
                self.col.evict(
                    p,
                    (BASE + 0x98000, BASE + 0xa4000),
                    {"com.apple.test.a", "com.apple.test.b"},
                    fileset_kc=FakeFilesetModule,
                )

    def test_shared_boundary_page_adrp_rejected_when_ambiguous(self) -> None:
        # Unmoved neighbor ends at 0x70ef4; victim starts at 0x70f00 (shared 4 KiB page 0x70000).
        # An ADRP to 0x70000 followed by NOP has no concrete byte offset and must fail closed.
        old_va = BASE + 0x70f00
        new_va = BASE + 0x30f00
        shared_page = BASE + 0x70000
        img = bytearray(0x2000)
        struct.pack_into("<I", img, 0, encode_adrp(16, old_va, shared_page))
        struct.pack_into("<I", img, 4, 0xd503201f)  # NOP (cannot disambiguate)
        segment_deltas = [
            (BASE + 0x60000, BASE + 0x70ef4, 0),
            (old_va, old_va + 0x2000, new_va - old_va),
        ]
        with self.assertRaisesRegex(ValueError, "ambiguous ADRP .* shared 4 KiB boundary page"):
            self.col._rewrite_adrp(
                img, 0, len(img), old_va, new_va, moved_ranges=[(old_va, old_va + 0x2000, new_va - old_va)],
                segment_deltas=segment_deltas,
            )

    def test_shared_boundary_page_adrp_disambiguated_by_add(self) -> None:
        # Same shared 4 KiB page 0x70000 (unmoved neighbor 0x60000..0x70ef4, victim 0x70f00..0x72f00).
        # ADRP x16, 0x70000; ADD x16, x16, #0xf00 unambiguously hits victim -> stays invariant.
        # ADRP x17, 0x70000; ADD x17, x17, #0x100 unambiguously hits neighbor -> rewritten to keep 0x70000.
        old_va = BASE + 0x70f00
        new_va = BASE + 0x30f00
        delta = new_va - old_va
        shared_page = BASE + 0x70000
        img = bytearray(0x2000)
        struct.pack_into("<I", img, 0, encode_adrp(16, old_va, shared_page))
        struct.pack_into("<I", img, 4, 0x91000210 | (0xf00 << 10))  # add x16, x16, #0xf00
        struct.pack_into("<I", img, 8, encode_adrp(17, old_va + 8, shared_page))
        struct.pack_into("<I", img, 12, 0x91000231 | (0x100 << 10))  # add x17, x17, #0x100
        segment_deltas = [
            (BASE + 0x60000, BASE + 0x70ef4, 0),
            (old_va, old_va + 0x2000, delta),
        ]
        count = self.col._rewrite_adrp(
            img, 0, len(img), old_va, new_va, moved_ranges=[(old_va, old_va + 0x2000, delta)],
            segment_deltas=segment_deltas,
        )
        self.assertEqual(count, 1)
        w0, _w1, w2, _w3 = struct.unpack_from("<4I", img, 0)
        self.assertEqual(self.col._adrp_decode(w0, new_va), shared_page + delta)
        self.assertEqual(self.col._adrp_decode(w2, new_va + 8), shared_page)

    def test_function_starts_overflow_and_negative_fail_closed(self) -> None:
        raw = build_synthetic_kc(
            kext_entries=[
                self._standard_kernel_entry(),
                {
                    "name": "com.apple.test.victim",
                    "header_off": 0x5000,
                    "segments": [("__TEXT_EXEC", 0x70000, 0x4000, [("__text", 0, 0x4000, 0x80000400)])],
                    "func_starts": [BASE + 0x70000],
                    "func_starts_slot_size": 4,
                },
            ],
            chained_ptrs=[],
        )
        kc = MiniKernelcache(raw)
        vm = kc.macho("com.apple.test.victim")
        # Move below header_va (0x4000 < 0x5000) -> fails closed
        with self.assertRaisesRegex(ValueError, "not strictly above"):
            self.col._update_function_starts(bytearray(raw), vm, BASE + 0x70000, BASE + 0x74000, 0x4000 - 0x70000)
        # Overflow slot with huge positive shift -> fails closed
        with self.assertRaisesRegex(ValueError, "exceeds allocated slot"):
            self.col._update_function_starts(bytearray(raw), vm, BASE + 0x70000, BASE + 0x74000, 0x40000000)

    def test_reserved_bundles_excluded_from_holes(self) -> None:
        # Regression test: evicted kext must NOT be placed into a stand-in-replaced or old-kernel
        # segment range (kc-build.py:stand_in() / remap.in_old_kernel() inspect those VAs).
        # Best-fit gap 0x30000..0x38000 is owned by a stood-in kext; victim must skip it and
        # land in the next smallest gap (0x24000..0x30000 -> 0x28f00 with page offset 0xf00).
        old_va = BASE + 0x70f00
        size = 0x2200
        raw = build_synthetic_kc(
            kext_entries=[
                self._standard_kernel_entry(),
                {
                    "name": "com.apple.test.stood_in",
                    "header_off": 0x5000,
                    "segments": [("__TEXT_EXEC", 0x30000, 0x8000, [("__text", 0, 0x8000, 0x80000400)])],
                },
                {
                    "name": "com.apple.test.victim",
                    "header_off": 0x6000,
                    "segments": [("__TEXT_EXEC", 0x70f00, size, [("__text", 0, size, 0x80000400)])],
                },
            ],
            chained_ptrs=[],
        )
        with tempfile.TemporaryDirectory() as td:
            p = Path(td) / "kc.bin"
            p.write_bytes(raw)
            moves = self.col.evict(
                p,
                (BASE + 0x60000, BASE + 0x90000),
                {"com.apple.test.victim"},
                fileset_kc=FakeFilesetModule,
                reserved_bundles={"com.apple.kernel", "com.apple.test.stood_in"},
            )
            self.assertEqual(len(moves), 1)
            _, m_old, m_new, m_size = moves[0]
            self.assertEqual((m_old, m_size), (old_va, size))
            self.assertFalse(m_new < BASE + 0x38000 and BASE + 0x30000 < m_new + size)
            self.assertFalse(m_new < BASE + 0x24000 and BASE + 0x20000 < m_new + size)
            self.assertEqual(m_new % PAGE, old_va % PAGE)

    def test_wiring_and_keep_list(self) -> None:
        source = COLLECTION_PY.read_text(encoding="utf-8")
        self.assertIn("evict(normalized,", source)
        self.assertIn("reserved_bundles=stand_ins | {'com.apple.kernel'}", source)
        self.assertIn("def _clear_unkept(start, end):", source)
        self.assertIn("Unsupported KC Step 1 clear loop", source)
        self.assertIn("'route-ir0'", source)
        self.assertIn("patch_kc_builder_for_segment_expansion", source)
        self.assertIn("patch_kc_native_for_rodata_split", source)
        self.assertLess(source.index("'route-ir0'"), source.index("normalize-bluetooth-codeless.py"))
        self.assertLess(source.index("evict(normalized,"), source.index("kc27-layout.py"))
        self.assertLess(source.index("evict(normalized,"), source.index("readback(candidate,"))
        self.assertLess(
            self.col.MODULES.index("MuyuAdspCore"),
            self.col.MODULES.index("MuyuSensors"),
        )

        keep = set(KEEP_TXT.read_text(encoding="utf-8").split())
        for bundle in (
            "com.apple.filesystems.smbfs",
            "com.apple.filesystems.nfs",
            "com.apple.filesystems.autofs",
            "com.apple.kec.Compression",
            "com.apple.kext.triggers",
            "com.apple.driver.AppleUSBAudio",
            "com.apple.driver.usb.AppleUSBHostiOSDevice",
            "com.apple.driver.usb.cdc.acm",
            "com.apple.driver.AppleUSBTopCaseDriver",
            "com.apple.driver.AppleHIDKeyboard",
        ):
            self.assertIn(bundle, keep)
        import json
        standin = json.loads((REPO / "tools/k27/kext/ARMPlatformStandIn.json").read_text(encoding="utf-8"))
        self.assertNotIn("com.apple.driver.AppleAudioClockLibs", standin.get("stands_in_for", []))

    def test_step1_clear_unkept_preserves_evicted_ranges(self) -> None:
        # Extract and execute the exact clear_replacement snippet injected into kc-build.py Step 1
        # against a dropped segment overlapping relocated kept kext segments.
        import ast, textwrap
        tree = ast.parse(COLLECTION_PY.read_text(encoding="utf-8"))
        snippet = None
        for node in ast.walk(tree):
            if isinstance(node, ast.Assign):
                for target in node.targets:
                    if isinstance(target, ast.Name) and target.id == "clear_replacement":
                        snippet = ast.literal_eval(node.value)
        self.assertIsNotNone(snippet)

        class _FakeKc:
            entries = {"com.apple.test.kept", "com.apple.test.dropped"}
            _segs = {
                "com.apple.test.kept": [
                    {"name": "__TEXT_EXEC", "va": 8, "size": 8},
                    {"name": "__DATA", "va": 20, "size": 4},
                    {"name": "__LINKEDIT", "va": 28, "size": 4},
                ],
                "com.apple.test.dropped": [
                    {"name": "__TEXT_EXEC", "va": 4, "size": 24},
                    {"name": "__LINKINFO", "va": 0, "size": 4},
                ],
            }
            def macho(self, name: str) -> dict:
                return {"segments": self._segs[name]}

        image = bytearray(range(1, 33))  # 32 non-zero bytes
        ns = {"kc": _FakeKc(), "keep": {"com.apple.test.kept"}, "old_off": lambda va: va, "image": image}
        exec(textwrap.dedent(snippet), ns)
        self.assertEqual(bytes(image[0:4]), bytes(range(1, 5)))
        self.assertEqual(bytes(image[4:8]), bytes(4))
        self.assertEqual(bytes(image[8:16]), bytes(range(9, 17)))
        self.assertEqual(bytes(image[16:20]), bytes(4))
        self.assertEqual(bytes(image[20:24]), bytes(range(21, 25)))
        self.assertEqual(bytes(image[24:28]), bytes(4))
        self.assertEqual(bytes(image[28:32]), bytes(range(29, 33)))


if __name__ == "__main__":
    unittest.main()
