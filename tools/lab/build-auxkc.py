#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline prototype and validator for XNU 27.3 MH_FILESET AuxKC (KCKindAuxiliary).

This tool does NOT link real Mach-O objects into a bootable AuxKC (kc_native.py and
kc-build.py currently emit BootKC-only images with cacheLevel=0 and PC-relative
BRANCH26/ADRP relocations). Instead it provides:

  1. check-module  Audit a native driver JSON descriptor + C/C++ sources for
                   standalone AuxKC readiness (dependencies, cross-kext calls).
  2. synth         Emit a minimal synthetic MH_FILESET AuxKC fixture matching the
                   on-disk layout XNU's arm_auxkc_init()/bootstrap.cpp expect.
  3. validate      Validate an MH_FILESET AuxKC image against XNU's
                   KCKindAuxiliary invariants and optionally a BootKC UUID/span.
"""
import argparse
import json
from pathlib import Path
import plistlib
import re
import struct
import sys
import uuid

MH_MAGIC_64 = 0xFEEDFACF
CPU_TYPE_ARM64 = 0x0100000C
MH_FILESET = 12

LC_SEGMENT_64 = 0x19
LC_DYLD_CHAINED_FIXUPS = 0x80000034
LC_FILESET_ENTRY = 0x80000035

VM_PROT_READ = 1
VM_PROT_WRITE = 2
VM_PROT_EXECUTE = 4

DYLD_CHAINED_PTR_64_KERNEL_CACHE = 8
DYLD_CHAINED_PTR_START_NONE = 0xFFFF

KC_LEVEL_PRIMARY = 0
KC_LEVEL_PAGEABLE = 1
KC_LEVEL_AUXILIARY = 3

PAGE_SIZE = 0x4000
BRANCH26_LIMIT = 1 << 27  # +/-128 MiB

CROSS_KEXT_SYMBOL_PATTERNS = (
    (re.compile(r'\bnative_ufs_part_(?:find|read)\b'), 'NativeUfs'),
    (re.compile(r'\barmcpu_spi_attach\b'), 'ARMPlatformStandIn/ArmCpu'),
    (re.compile(r'\bmuyu_adsp_vrm_enable\b'), 'MuyuAdspCore'),
    (re.compile(r'\bmuyu_audio_pcm_transport\b'), 'MuyuAudioBackend'),
    (re.compile(r'\berhai_audio_devices_attach_mask\b'), 'MuyuAudioOutput'),
)


def _align_up(value, align=PAGE_SIZE):
    return (value + align - 1) & ~(align - 1)


def _cstr(raw):
    return raw.split(b'\0', 1)[0].decode('ascii', errors='replace')


def _parse_macho_header(data):
    if len(data) < 32:
        raise ValueError('Image truncated before mach_header_64')
    magic, cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, reserved = struct.unpack_from('<8I', data, 0)
    if magic != MH_MAGIC_64:
        raise ValueError(f'Not a 64-bit Mach-O (magic={magic:#x})')
    if cputype != CPU_TYPE_ARM64:
        raise ValueError(f'Unexpected cputype={cputype:#x}, expected ARM64')
    if 32 + sizeofcmds > len(data):
        raise ValueError('Load commands extend past end of image')
    return {
        'magic': magic,
        'cputype': cputype,
        'cpusubtype': cpusubtype,
        'filetype': filetype,
        'ncmds': ncmds,
        'sizeofcmds': sizeofcmds,
        'flags': flags,
        'reserved': reserved,
    }


def _parse_load_commands(data, header):
    segments = []
    fileset_entries = []
    chained_fixups = None
    off = 32
    end = 32 + header['sizeofcmds']
    for idx in range(header['ncmds']):
        if off + 8 > end:
            raise ValueError(f'Load command {idx} truncated')
        cmd, cmdsize = struct.unpack_from('<II', data, off)
        if cmdsize < 8 or off + cmdsize > end:
            raise ValueError(f'Load command {idx} invalid cmdsize={cmdsize}')
        if cmd == LC_SEGMENT_64:
            if cmdsize < 72:
                raise ValueError(f'LC_SEGMENT_64 {idx} truncated')
            segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, nsects, segflags = struct.unpack_from(
                '<16s4Q4I', data, off + 8
            )
            sections = []
            for s in range(nsects):
                soff = off + 72 + s * 80
                if soff + 80 > off + cmdsize:
                    raise ValueError(f'section_64 {s} truncated in {_cstr(segname)}')
                sectname, s_segname, s_addr, s_size, s_off, s_align, s_reloff, s_nreloc, s_flags = struct.unpack_from(
                    '<16s16s2Q5I', data, soff
                )
                sections.append({
                    'sectname': _cstr(sectname),
                    'segname': _cstr(s_segname),
                    'addr': s_addr,
                    'size': s_size,
                    'offset': s_off,
                    'align': s_align,
                    'reloff': s_reloff,
                    'nreloc': s_nreloc,
                    'flags': s_flags,
                })
            segments.append({
                'segname': _cstr(segname),
                'vmaddr': vmaddr,
                'vmsize': vmsize,
                'fileoff': fileoff,
                'filesize': filesize,
                'maxprot': maxprot,
                'initprot': initprot,
                'flags': segflags,
                'sections': sections,
            })
        elif cmd == LC_FILESET_ENTRY:
            if cmdsize < 32:
                raise ValueError(f'LC_FILESET_ENTRY {idx} truncated')
            vmaddr, fileoff, name_off, reserved = struct.unpack_from('<2Q2I', data, off + 8)
            if name_off >= cmdsize:
                raise ValueError(f'LC_FILESET_ENTRY {idx} name offset out of range')
            entry_id = _cstr(data[off + name_off:off + cmdsize])
            fileset_entries.append({'entry_id': entry_id, 'vmaddr': vmaddr, 'fileoff': fileoff})
        elif cmd == LC_DYLD_CHAINED_FIXUPS:
            if cmdsize < 16:
                raise ValueError(f'LC_DYLD_CHAINED_FIXUPS {idx} truncated')
            dataoff, datasize = struct.unpack_from('<II', data, off + 8)
            chained_fixups = {'dataoff': dataoff, 'datasize': datasize}
        off += cmdsize
    return segments, fileset_entries, chained_fixups


def _find_section(segments, segname, sectname):
    for seg in segments:
        if seg['segname'] == segname:
            for sect in seg['sections']:
                if sect['sectname'] == sectname:
                    return seg, sect
    return None, None


def _parse_prelink_info(data, segments):
    _, sect = _find_section(segments, '__PRELINK_INFO', '__info')
    if sect is None:
        return None
    if sect['offset'] + sect['size'] > len(data):
        raise ValueError('__PRELINK_INFO,__info extends past end of image')
    raw = data[sect['offset']:sect['offset'] + sect['size']].rstrip(b'\0')
    return plistlib.loads(raw)


def _walk_chained_fixups(data, chained_fixups, segments):
    base = chained_fixups['dataoff']
    size = chained_fixups['datasize']
    if base + size > len(data) or size < 28:
        raise ValueError('LC_DYLD_CHAINED_FIXUPS payload truncated')
    fixups_ver, starts_off, imports_off, syms_off, imports_cnt, imports_fmt, sym_fmt = struct.unpack_from(
        '<7I', data, base
    )
    if starts_off + 4 > size:
        raise ValueError('dyld_chained_starts_in_image truncated')
    seg_count, = struct.unpack_from('<I', data, base + starts_off)
    if starts_off + 4 + 4 * seg_count > size:
        raise ValueError('seg_info_offset table truncated')
    if seg_count > len(segments):
        raise ValueError(f'seg_count {seg_count} exceeds LC_SEGMENT_64 count {len(segments)}')
    stats = {'fixups_version': fixups_ver, 'pointers': 0, 'levels': {}, 'errors': []}
    for seg_idx in range(seg_count):
        rel, = struct.unpack_from('<I', data, base + starts_off + 4 + 4 * seg_idx)
        if rel == 0:
            continue
        soff = base + starts_off + rel
        if soff + 24 > base + size:
            raise ValueError(f'dyld_chained_starts_in_segment[{seg_idx}] truncated')
        s_size, page_size, ptr_fmt, seg_off, max_valid, page_count = struct.unpack_from('<IHHQIH', data, soff)
        if ptr_fmt != DYLD_CHAINED_PTR_64_KERNEL_CACHE:
            stats['errors'].append(f'segment {seg_idx}: unsupported pointer_format={ptr_fmt}')
            continue
        if soff + 22 + 2 * page_count > base + size:
            raise ValueError(f'page_start table truncated for segment {seg_idx}')
        for page_idx in range(page_count):
            start_in_page, = struct.unpack_from('<H', data, soff + 22 + 2 * page_idx)
            if start_in_page == DYLD_CHAINED_PTR_START_NONE:
                continue
            cur = seg_off + page_idx * page_size + start_in_page
            seen = set()
            while True:
                if cur in seen or cur + 8 > len(data):
                    stats['errors'].append(f'segment {seg_idx} page {page_idx}: invalid chain offset {cur:#x}')
                    break
                seen.add(cur)
                raw, = struct.unpack_from('<Q', data, cur)
                level = (raw >> 30) & 0x3
                nxt = (raw >> 51) & 0xFFF
                stats['pointers'] += 1
                stats['levels'][level] = stats['levels'].get(level, 0) + 1
                if level not in (KC_LEVEL_PRIMARY, KC_LEVEL_AUXILIARY):
                    stats['errors'].append(
                        f'segment {seg_idx} offset {cur:#x}: unexpected cacheLevel={level} '
                        f'(expected {KC_LEVEL_PRIMARY} or {KC_LEVEL_AUXILIARY})'
                    )
                if nxt == 0:
                    break
                cur += nxt * 4
    return stats


def _extract_boot_kc_info(boot_kc_path):
    data = boot_kc_path.read_bytes()
    hdr = _parse_macho_header(data)
    if hdr['filetype'] != MH_FILESET:
        raise ValueError(f'BootKC {boot_kc_path} is not MH_FILESET')
    segs, _, _ = _parse_load_commands(data, hdr)
    info = _parse_prelink_info(data, segs)
    if not isinstance(info, dict):
        raise ValueError(f'BootKC {boot_kc_path} lacks __PRELINK_INFO,__info dictionary')
    kc_id = info.get('_PrelinkKCID')
    non_le = [s for s in segs if s['segname'] != '__LINKEDIT' and s['vmsize'] > 0]
    span = (max(s['vmaddr'] + s['vmsize'] for s in non_le) - min(s['vmaddr'] for s in non_le)) if non_le else 0
    return {'uuid': kc_id, 'span': span}


def validate_auxkc(path, boot_kc_path=None):
    data = Path(path).read_bytes()
    hdr = _parse_macho_header(data)
    errors = []
    warnings = []
    if hdr['filetype'] != MH_FILESET:
        errors.append(f'filetype={hdr["filetype"]}, expected MH_FILESET ({MH_FILESET})')
    segs, entries, fixups = _parse_load_commands(data, hdr)
    if not segs:
        errors.append('No LC_SEGMENT_64 commands found')
    non_le = [s for s in segs if s['segname'] != '__LINKEDIT']
    if segs:
        if segs[-1]['segname'] != '__LINKEDIT':
            warnings.append('Last LC_SEGMENT_64 is not __LINKEDIT')
        lowest = min(s['vmaddr'] for s in segs)
        if lowest != 0:
            errors.append(f'Lowest vmaddr is {lowest:#x}; arm_auxkc_init() expects base 0')
        # Verify non-overlapping VM ranges
        by_va = sorted((s for s in segs if s['vmsize'] > 0), key=lambda s: s['vmaddr'])
        for left, right in zip(by_va, by_va[1:]):
            if left['vmaddr'] + left['vmsize'] > right['vmaddr']:
                errors.append(
                    f'Overlapping segments {left["segname"]} and {right["segname"]}'
                )
        # Verify RW segments precede RO/RX segments (arm_init.c:318-320, arm_vm_init.c:1239-1242)
        seen_ro = False
        for seg in non_le:
            is_rw = bool(seg['initprot'] & VM_PROT_WRITE)
            if is_rw and seen_ro:
                errors.append(f'RW segment {seg["segname"]} appears after RO/RX segment')
            elif not is_rw:
                seen_ro = True
        for seg in segs:
            if seg['fileoff'] + seg['filesize'] > len(data):
                errors.append(f'Segment {seg["segname"]} file range exceeds image size')

    if not entries:
        errors.append('No LC_FILESET_ENTRY commands found')
    else:
        for ent in entries:
            if not any(s['vmaddr'] <= ent['vmaddr'] < s['vmaddr'] + s['vmsize'] for s in segs):
                errors.append(f'LC_FILESET_ENTRY {ent["entry_id"]} vmaddr {ent["vmaddr"]:#x} outside segments')

    info = _parse_prelink_info(data, segs)
    aux_uuid = None
    boot_uuid = None
    bundle_ids = []
    if not isinstance(info, dict):
        errors.append('Missing or invalid __PRELINK_INFO,__info plist dictionary')
    else:
        aux_uuid = info.get('_PrelinkKCID')
        boot_uuid = info.get('_BootKCID')
        if not isinstance(aux_uuid, (bytes, bytearray)) or len(aux_uuid) != 16:
            errors.append('__PRELINK_INFO missing 16-byte _PrelinkKCID')
        if not isinstance(boot_uuid, (bytes, bytearray)) or len(boot_uuid) != 16:
            errors.append('__PRELINK_INFO missing 16-byte _BootKCID')
        dicts = info.get('_PrelinkInfoDictionary')
        if not isinstance(dicts, list) or not dicts:
            errors.append('__PRELINK_INFO missing non-empty _PrelinkInfoDictionary')
        else:
            bundle_ids = [d.get('CFBundleIdentifier', '') for d in dicts if isinstance(d, dict)]

    _, receipt = _find_section(segs, '__RECEIPT_INFO', '__aux_kc_receipt')
    has_receipt = receipt is not None and receipt['size'] > 0
    if not has_receipt:
        warnings.append(
            'Missing __RECEIPT_INFO,__aux_kc_receipt section '
            '(kext_receipt() returns KERN_INVALID_KC; bypassed on ARM64 loadFileSetKexts only because '
            'VM_MAPPED_KEXTS is defined as 0)'
        )

    fixup_stats = None
    if fixups is None:
        warnings.append('No LC_DYLD_CHAINED_FIXUPS command present')
    else:
        fixup_stats = _walk_chained_fixups(data, fixups, segs)
        errors.extend(fixup_stats['errors'])

    aux_span = max((s['vmaddr'] + s['vmsize'] for s in segs), default=0)
    boot_span = None
    if boot_kc_path is not None:
        boot = _extract_boot_kc_info(Path(boot_kc_path))
        boot_span = boot['span']
        if boot['uuid'] is None:
            errors.append('BootKC lacks _PrelinkKCID (required by OSKext::validateKCFileSetUUID)')
        elif boot_uuid != boot['uuid']:
            errors.append('AuxKC _BootKCID does not match BootKC _PrelinkKCID')
        if aux_span + boot_span >= BRANCH26_LIMIT:
            warnings.append(
                f'Combined AuxKC+BootKC span ({(aux_span + boot_span) / (1024 * 1024):.1f} MiB) '
                'exceeds ARM64 BRANCH26 range (128 MiB); cross-collection calls require GOT/islands'
            )

    return {
        'ok': not errors,
        'errors': errors,
        'warnings': warnings,
        'size': len(data),
        'aux_span': aux_span,
        'boot_span': boot_span,
        'has_receipt': has_receipt,
        'entries': [e['entry_id'] for e in entries],
        'bundles': bundle_ids,
        'aux_uuid': str(uuid.UUID(bytes=bytes(aux_uuid))) if isinstance(aux_uuid, (bytes, bytearray)) and len(aux_uuid) == 16 else None,
        'boot_uuid': str(uuid.UUID(bytes=bytes(boot_uuid))) if isinstance(boot_uuid, (bytes, bytearray)) and len(boot_uuid) == 16 else None,
        'fixups': fixup_stats,
    }


def _pack_segment(segname, vmaddr, vmsize, fileoff, filesize, maxprot, initprot, sections=()):
    hdr = struct.pack(
        '<II16s4Q4I',
        LC_SEGMENT_64,
        72 + 80 * len(sections),
        segname.encode('ascii').ljust(16, b'\0'),
        vmaddr,
        vmsize,
        fileoff,
        filesize,
        maxprot,
        initprot,
        len(sections),
        0,
    )
    body = b''.join(
        struct.pack(
            '<16s16s2Q8I',
            s['sectname'].encode('ascii').ljust(16, b'\0'),
            segname.encode('ascii').ljust(16, b'\0'),
            s['addr'],
            s['size'],
            s['offset'],
            s.get('align', 0),
            0,
            0,
            s.get('flags', 0),
            0,
            0,
            0,
        )
        for s in sections
    )
    return hdr + body


def _pack_fileset_entry(entry_id, vmaddr, fileoff):
    raw_name = entry_id.encode('ascii') + b'\0'
    cmdsize = _align_up(32 + len(raw_name), 8)
    padded = raw_name.ljust(cmdsize - 32, b'\0')
    return struct.pack('<II2Q2I', LC_FILESET_ENTRY, cmdsize, vmaddr, fileoff, 32, 0) + padded


def _make_chained_ptr(target, cache_level, nxt=0, is_auth=0):
    return (target & 0x3FFFFFFF) | ((cache_level & 0x3) << 30) | ((nxt & 0xFFF) << 51) | ((is_auth & 1) << 63)


def synthesize_auxkc(out_path, descriptor_path, boot_kc_uuid, aux_kc_uuid=None, include_receipt=True,
                     pointer_levels=(KC_LEVEL_PRIMARY, KC_LEVEL_AUXILIARY), rw_after_ro=False):
    """Emit a synthetic (non-bootable) MH_FILESET AuxKC image for contract testing."""
    desc = json.loads(Path(descriptor_path).read_text())
    bundle_id = desc['bundle']
    boot_id = uuid.UUID(boot_kc_uuid)
    aux_id = uuid.UUID(aux_kc_uuid) if aux_kc_uuid else uuid.uuid5(uuid.NAMESPACE_URL, f'auxkc:{bundle_id}:{boot_id}')

    # Layout (base 0):
    #   0x0000:  __DATA          (RW) - chained pointers at +0x1000 (cacheLevel 0 & 3)
    #   0x4000:  __TEXT          (RO) - embedded kext stub header target
    #   0x8000:  __TEXT_EXEC     (RX) - placeholder instructions (non-bootable NOP/RET)
    #   0xC000:  __PRELINK_INFO  (RO) - __info XML plist
    #   0x10000: __RECEIPT_INFO  (RO) - optional __aux_kc_receipt page
    #   0x14000: __LINKEDIT      (RO) - LC_DYLD_CHAINED_FIXUPS blob
    data_off = 0x0
    text_off = 0x4000
    exec_off = 0x8000
    info_off = 0xC000
    receipt_off = 0x10000 if include_receipt else None
    link_off = 0x14000 if include_receipt else 0x10000

    entry_dict = {
        'CFBundleIdentifier': bundle_id,
        'CFBundleVersion': desc.get('version', '1.0.0'),
        'OSBundleLibraries': desc.get('libraries', {}),
        'IOKitPersonalities': desc.get('personalities', {}),
        '_PrelinkExecutableLoadAddr': exec_off,
        '_PrelinkExecutableSize': PAGE_SIZE,
    }
    plist_obj = {
        '_PrelinkKCID': aux_id.bytes,
        '_BootKCID': boot_id.bytes,
        '_PrelinkInfoDictionary': [entry_dict],
    }
    plist_bytes = plistlib.dumps(plist_obj, fmt=plistlib.FMT_XML)
    if len(plist_bytes) > PAGE_SIZE:
        raise ValueError(f'Prelink plist ({len(plist_bytes)} B) exceeds single {PAGE_SIZE} B page')

    # Build LC_DYLD_CHAINED_FIXUPS for segment index 0 (__DATA).
    num_segs = 5 + (1 if include_receipt else 0)
    offsets = [0] * num_segs
    seg_starts_rel = 4 + 4 * num_segs
    offsets[0] = seg_starts_rel
    seg_info = struct.pack('<IHHQIH', 24, PAGE_SIZE, DYLD_CHAINED_PTR_64_KERNEL_CACHE, data_off, 0, 1)
    seg_info += struct.pack('<H', 0)  # first chain pointer at offset 0 of __DATA
    seg_info = seg_info.ljust(_align_up(len(seg_info), 8), b'\0')
    starts_in_image = struct.pack('<I', num_segs) + struct.pack(f'<{num_segs}I', *offsets) + seg_info
    fixups_blob = struct.pack('<7I', 0, 28, 28 + len(starts_in_image), 28 + len(starts_in_image), 0, 1, 0)
    fixups_blob += starts_in_image + b'\x00' * 8
    fixups_blob = fixups_blob.ljust(_align_up(len(fixups_blob), 8), b'\0')
    total_size = link_off + _align_up(len(fixups_blob), PAGE_SIZE)

    image = bytearray(total_size)
    # Placeholder kext exec stub: nop; ret
    struct.pack_into('<II', image, exec_off, 0xD503201F, 0xD65F03C0)
    # __PRELINK_INFO XML plist
    image[info_off:info_off + len(plist_bytes)] = plist_bytes
    # Optional receipt bytes
    receipt_bytes = b'AUXKC-SYNTH-RECEIPT\0'
    if include_receipt:
        image[receipt_off:receipt_off + len(receipt_bytes)] = receipt_bytes
    # __LINKEDIT chained fixups
    image[link_off:link_off + len(fixups_blob)] = fixups_blob

    seg_cmds = []
    if not rw_after_ro:
        seg_cmds.append(_pack_segment('__DATA', data_off, PAGE_SIZE, data_off, PAGE_SIZE, 3, 3))
        seg_cmds.append(_pack_segment('__TEXT', text_off, PAGE_SIZE, text_off, PAGE_SIZE, 1, 1))
    else:
        seg_cmds.append(_pack_segment('__TEXT', text_off, PAGE_SIZE, text_off, PAGE_SIZE, 1, 1))
        seg_cmds.append(_pack_segment('__DATA', data_off, PAGE_SIZE, data_off, PAGE_SIZE, 3, 3))
    seg_cmds.append(_pack_segment('__TEXT_EXEC', exec_off, PAGE_SIZE, exec_off, PAGE_SIZE, 5, 5))
    seg_cmds.append(_pack_segment(
        '__PRELINK_INFO', info_off, PAGE_SIZE, info_off, PAGE_SIZE, 1, 1,
        sections=[{'sectname': '__info', 'addr': info_off, 'size': len(plist_bytes), 'offset': info_off}],
    ))
    if include_receipt:
        seg_cmds.append(_pack_segment(
            '__RECEIPT_INFO', receipt_off, PAGE_SIZE, receipt_off, PAGE_SIZE, 1, 1,
            sections=[{
                'sectname': '__aux_kc_receipt',
                'addr': receipt_off,
                'size': len(receipt_bytes),
                'offset': receipt_off,
            }],
        ))
    seg_cmds.append(_pack_segment('__LINKEDIT', link_off, total_size - link_off, link_off, total_size - link_off, 1, 1))

    cmds = list(seg_cmds)
    cmds.append(_pack_fileset_entry(bundle_id, text_off, text_off))
    cmds.append(struct.pack('<IIII', LC_DYLD_CHAINED_FIXUPS, 16, link_off, len(fixups_blob)))
    cmds_blob = b''.join(cmds)
    header = struct.pack('<8I', MH_MAGIC_64, CPU_TYPE_ARM64, 2, MH_FILESET, len(cmds), len(cmds_blob), 0, 0)
    if 32 + len(cmds_blob) > PAGE_SIZE:
        raise ValueError('MH_FILESET header exceeds single page')
    image[0:32] = header
    image[32:32 + len(cmds_blob)] = cmds_blob
    # Place chain pointers at page-internal offset 0x1000 (inside __DATA [0, 0x4000)).
    ptr_off = 0x1000
    for i in range(len(pointer_levels)):
        level = pointer_levels[i]
        nxt = 2 if i + 1 < len(pointer_levels) else 0
        target = 0x1000 if level == KC_LEVEL_PRIMARY else exec_off
        struct.pack_into('<Q', image, ptr_off + i * 8, _make_chained_ptr(target, level, nxt=nxt))
    # Update page_start[0] in dyld_chained_starts_in_segment
    page_start_pos = link_off + 28 + seg_starts_rel + 22
    struct.pack_into('<H', image, page_start_pos, ptr_off)

    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    out_path.write_bytes(image)
    return {'path': str(out_path), 'size': len(image), 'bundle': bundle_id, 'aux_uuid': str(aux_id), 'boot_uuid': str(boot_id)}


def check_module(descriptor_path, boot_kc_span=0x5D40000):
    desc_path = Path(descriptor_path)
    desc = json.loads(desc_path.read_text())
    bundle_id = desc['bundle']
    libs = sorted(desc.get('libraries', {}).keys())
    kpi_libs = [lib for lib in libs if lib.startswith('com.apple.kpi.')]
    apple_family_libs = [lib for lib in libs if lib.startswith('com.apple.') and not lib.startswith('com.apple.kpi.')]
    native_libs = [lib for lib in libs if not lib.startswith('com.apple.')]

    cross_calls = {}
    for src in sorted(desc_path.parent.glob('*')):
        if src.suffix not in ('.c', '.cc', '.cpp', '.h', '.inc'):
            continue
        text = src.read_text(errors='ignore')
        for pattern, owner in CROSS_KEXT_SYMBOL_PATTERNS:
            if pattern.search(text):
                cross_calls.setdefault(owner, set()).add(src.name)

    blockers = []
    if native_libs:
        blockers.append(f'Declares native-kext OSBundleLibraries: {native_libs}')
    for owner, files in sorted(cross_calls.items()):
        blockers.append(f'Direct C symbol import from {owner} in {sorted(files)}')

    headroom = BRANCH26_LIMIT - boot_kc_span
    return {
        'bundle': bundle_id,
        'kpi_libs': kpi_libs,
        'apple_family_libs': apple_family_libs,
        'native_libs': native_libs,
        'cross_calls': {k: sorted(v) for k, v in sorted(cross_calls.items())},
        'branch26_headroom_bytes': headroom,
        'standalone_clean': not blockers,
        'blockers': blockers,
    }


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest='cmd', required=True)

    p_check = sub.add_parser('check-module', help='Audit a native driver descriptor for AuxKC readiness')
    p_check.add_argument('descriptor', type=Path)
    p_check.add_argument('--boot-kc-span', type=lambda s: int(s, 0), default=0x5D40000)

    p_synth = sub.add_parser('synth', help='Emit a synthetic offline MH_FILESET AuxKC fixture')
    p_synth.add_argument('output', type=Path)
    p_synth.add_argument('--descriptor', type=Path, required=True)
    p_synth.add_argument('--boot-kc-uuid', required=True)
    p_synth.add_argument('--aux-kc-uuid')
    p_synth.add_argument('--no-receipt', action='store_true')

    p_val = sub.add_parser('validate', help='Validate an MH_FILESET AuxKC image')
    p_val.add_argument('auxkc', type=Path)
    p_val.add_argument('--boot-kc', type=Path)

    args = parser.parse_args(argv)
    if args.cmd == 'check-module':
        result = check_module(args.descriptor, args.boot_kc_span)
        print(json.dumps(result, indent=2))
        return 0 if result['standalone_clean'] else 1
    if args.cmd == 'synth':
        result = synthesize_auxkc(
            args.output,
            args.descriptor,
            args.boot_kc_uuid,
            aux_kc_uuid=args.aux_kc_uuid,
            include_receipt=not args.no_receipt,
        )
        print(json.dumps(result, indent=2))
        return 0
    if args.cmd == 'validate':
        result = validate_auxkc(args.auxkc, boot_kc_path=args.boot_kc)
        print(json.dumps(result, indent=2))
        return 0 if result['ok'] else 1
    return 2


if __name__ == '__main__':
    sys.exit(main())
