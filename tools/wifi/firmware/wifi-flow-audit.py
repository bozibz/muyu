#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Recheck the local muyu Wi-Fi evidence without contacting the device."""
import argparse
import hashlib
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys


ROOT = Path(__file__).resolve().parents[3]
WIFI = ROOT / 'drivers/soc/wifi/PianoWifi'
MODULES = {
    'cnss2.ko': '693ad24c4f77c5202683aea73fe1852ba6a8ff4cc232668b3e2426b3b2e992f3',
    'qca_cld3_kiwi_v2.ko': '4b72eef974a432d76a5d011371e85d633efcdee2d052c7c02ec3d15bd4acf4bb',
}


def require(condition, detail):
    if not condition:
        raise ValueError(detail)


def disassemble(tool, module, functions):
    with module.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    require(digest == MODULES[module.name], f'{module.name} changed, recheck offsets for {digest}')
    text = subprocess.check_output([tool, '-dr', '--no-show-raw-insn',
                                    '--disassemble-symbols=' + ','.join(functions), str(module)], text=True)
    sections = re.split(r'(?m)^[0-9a-f]+ <([^>]+)>:\s*$', text)
    bodies = dict(zip(sections[1::2], sections[2::2]))
    # Symbol-only objdump truncates these functions in the pinned module.
    for name, start, end in [('htc_try_send', 0x6fb58, 0x71504),
                             ('dp_vdev_attach_wifi3', 0x17338, 0x17d40),
                             ('hdd_start_adapter', 0x2314a4, 0x231c00),
                             ('wma_mc_process_handler', 0x39c3f0, 0x39e760),
                             ('wma_handle_channel_switch_resp', 0x38028c, 0x380578),
                             ('wma_vdev_start_resp_handler', 0x380888, 0x380da4)]:
        if name not in functions:
            continue
        full = subprocess.check_output([tool, '-dr', '--no-show-raw-insn', '-j', '.text',
                                        f'--start-address={start:#x}', f'--stop-address={end:#x}', str(module)], text=True)
        require(re.findall(r'(?m)^[0-9a-f]+ <([^>]+)>:', full) == [name], f'check {name} range')
        bodies[name] = full
    for name, calls in functions.items():
        require(name in bodies, f'missing function {name}')
        targets = re.findall(r'R_AARCH64_(?:CALL26|JUMP26)\s+(\S+)', bodies[name])
        for target in calls:
            require(target in targets, f'missing call {name} -> {target}')
    print(f'{module.name} SHA-256 verified, {len(functions)} functions, {sum(map(len, functions.values()))} call checks')
    return bodies


def at(body, offset, pattern):
    match = re.search(rf'(?m)^[ \t]*0*{offset:x}:[ \t]+{pattern}(?=[ \t]|$)', body)
    require(match, f'expected {pattern} at .text+0x{offset:x}')
    return match


def section_bytes(tool, module, section):
    dump = subprocess.check_output([tool, '-s', '-j', section, str(module)], text=True)
    data = bytearray()
    for row in re.finditer(r'(?m)^ +([0-9a-f]+) ((?:[0-9a-f]{8} ){4})', dump):
        require(int(row[1], 16) == len(data), f'noncontiguous {section} dump')
        data.extend(bytes.fromhex(row[2]))
    return data


def check_reo_table(symbols, data, bodies):
    for name, offset in [('hw_srng_table_kiwi', 0x10df0), ('reo_dest_ring_remap', 0xffcc)]:
        require(re.search(rf'(?m)^0*{offset:x}\s+[^\n]*\.data\s+[^\n]*\s{name}$', symbols), f'check {name}')
    at(bodies['hal_kiwi_attach'], 0x3dccb0, r'R_AARCH64_ADR_PREL_PG_HI21\s+hw_srng_table_kiwi')
    at(bodies['hal_srng_setup_idx'], 0x3d6744, r'mov\s+w8, #0x24')
    require(len(data) >= 0x10df0 + 36, 'short Kiwi ring table')
    start, count, words, r0, r2, stride0, stride2 = struct.unpack_from('<IHHIIHH', data, 0x10df0)
    require((start, count, words, r0, r2, stride0, stride2) == (1, 8, 8, 0xa384e4, 0xa3b048, 0x78, 8),
            'check Kiwi REO destination register geometry')
    require(data[0x10df0 + 0x14] == 0, 'check REO ring ID branch')
    ops = bodies['dp_initialize_arch_ops_be']
    at(ops, 0x3b9840, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3bb064')
    at(ops, 0x3b9848, r'str\s+x8, \[x0, #0x270\]')
    at(bodies['dp_soc_srng_init'], 0x3c6c18, r'mov\s+w8, #0x30a0')
    at(bodies['dp_soc_srng_init'], 0x3c6c20, r'add\s+x26, x19, x8')
    at(bodies['dp_soc_srng_init'], 0x3c6c28, r'ldrb\s+w8, \[x26\]')
    at(bodies['dp_soc_srng_init'], 0x3c6c74, r'ldr\s+x8, \[x19, #0x750\]')
    at(bodies['dp_soc_srng_init'], 0x3c6c80, r'mov\s+w2, wzr')
    at(bodies['dp_soc_srng_init'], 0x3c6c84, r'mov\s+w3, w21')
    at(bodies['dp_soc_srng_init'], 0x3c6ca4, r'blr\s+x8')
    setup = bodies['dp_srng_init_idx']
    at(setup, 0x3c1dd8, r'mov\s+w20, w3')
    at(setup, 0x3c1de0, r'mov\s+w22, w2')
    at(setup, 0x3c1fc4, r'mov\s+w1, w22')
    at(setup, 0x3c1fc8, r'mov\s+w2, w20')
    hal = bodies['hal_srng_setup_idx']
    at(hal, 0x3d6778, r'mov\s+w20, w2')
    at(hal, 0x3d677c, r'ldrb\s+w9, \[x27, #0x14\]!')
    at(hal, 0x3d6780, r'cbz\s+w9, 0x3d6794')
    at(hal, 0x3d6794, r'ldr\s+w8, \[x8\]')
    at(hal, 0x3d6798, r'add\s+w26, w8, w20')
    at(hal, 0x3d69dc, r'mul\s+w9, w9, w20')
    at(hal, 0x3d6a04, r'mul\s+w8, w8, w20')
    at(bodies['hal_reo_ring_remap_value_get_be'], 0x3d349c, r'R_AARCH64_ADR_PREL_PG_HI21\s+reo_dest_ring_remap')
    at(bodies['hal_reo_ring_remap_value_get_be'], 0x3d34a4, r'ldr\s+w0, \[x9, x8, lsl #2\]')
    selectors = struct.unpack_from('<8I', data, 0xffcc)
    require(selectors == (1, 2, 3, 4, 7, 8, 9, 10), 'review generic REO selectors')
    index = selectors.index(7)
    print(f'Generic selector 7: index {index}, SRNG ID {start + index}, R0/R2 {r0 + index * stride0:#x}/'
          f'{r2 + index * stride2:#x}. Hardware steering not established.')
    print(f'Kiwi REO table: first ID {start}, capacity {count}, {words * 4} B/entry, generic selectors {selectors}')


def check_rx_rings(rodata, bodies):
    attach = bodies['dp_soc_attach_target_wifi3']
    for offset in (0x16d38, 0x16d50, 0x16e94):
        at(attach, offset - 4, r'mov\s+w3, #0xe')
        at(attach, offset, r'R_AARCH64_CALL26\s+htt_srng_setup')
    err = bodies['dp_htt_setup_rxdma_err_dst_ring']
    at(err, 0x3c4594, r'mov\s+w3, #0xf')
    at(err, 0x3c4598, r'R_AARCH64_CALL26\s+htt_srng_setup')
    ring = bodies['htt_srng_setup']
    at(ring, 0x4768, r'mov\s+w21, w3')
    at(ring, 0x48b8, r'sub\s+w8, w21, #0xe')
    at(ring, 0x48c4, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x179388')
    at(ring, 0x48dc, r'adr\s+x10, 0x48ec')
    at(ring, 0x48e0, r'ldrb\s+w11, \[x9, x8\]')
    at(ring, 0x48e4, r'add\s+x10, x10, x11, lsl #2')
    require([0x48ec + 4 * n for n in rodata[0x179388:0x17938a]] == [0x48f8, 0x4924],
            'review HTT ring switch targets')
    at(ring, 0x48fc, r'lsl\s+w8, w25, #4')
    at(ring, 0x4900, r'sub\s+w8, w8, w25')
    for offset, hardware, dest, ident in [(0x4904, 0xb8, 0x491c, 'w22, #0x5'),
                                          (0x4e50, 0xb9, 0x4e5c, 'w22, wzr'),
                                          (0x4d74, 0xba, 0x4d8c, 'w22, #0x6')]:
        at(ring, offset, rf'add\s+w[89], w8, #0x{hardware:x}')
        at(ring, dest, rf'mov\s+{ident}')
    at(ring, 0x4930, r'mov\s+w22, #0x7')
    at(ring, 0x4a50, r'str\s+w22, \[sp, #0x14\]')
    at(ring, 0x4b00, r'ldr\s+w10, \[sp, #0x14\]')
    at(ring, 0x4b10, r'orr\s+w10, w23, w10, lsl #16')
    print('SRNG branches: HAL 14 IDs 0xb8/0xb9/0xba + 15*n -> HTT 5/0/6, HAL 15 -> HTT 7')


def check_config(rodata, relocs, bodies):
    meta = bodies['cfg_ini_item_handler']
    at(meta, 0x36a4, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x16e190')
    at(meta, 0x36ac, r'mov\s+w22, #0x28')
    at(meta, 0x36d8, r'madd\s+x26, x20, x22, x21')
    section = re.search(r'(?ms)^RELOCATION RECORDS FOR \[\.rodata\]:\s*(.*?)(?=^RELOCATION RECORDS FOR |\Z)', relocs)
    require(section, 'missing config name relocations')
    attach = bodies['wlan_cfg_soc_attach']
    for entry, key, offset, upper, read, store, field in [
        (0x16efc8, 'dp_pdev_lmac_ring', 0x150, 1, 0x3d97f8, 0x3d9804, 0x20),
        (0x16f900, 'mon_drop_thresh', 0x210, 256, 0x3d9c84, 0x3d9c8c, 0x290),
        (0x16ffe0, 'dp_rx_buffer_size', 0x290, 4096, 0x3d9f30, 0x3d9f38, 0x84),
    ]:
        ref = re.search(rf'(?m)^0*{entry:x}\s+R_AARCH64_ABS64\s+\.rodata\+0x([0-9a-f]+)$', section[1])
        require(ref and rodata.startswith(key.encode() + b'\0', int(ref[1], 16)), f'check name {key}')
        require((entry - 0x16e190) % 40 == 0 and entry + 40 <= len(rodata), f'check config row {key}')
        pos, kind, low, high = struct.unpack_from('<II8xII', rodata, entry + 8)
        require((pos, kind, low, high) == (offset, 1, 1536 if offset == 0x290 else 0, upper), f'check bounds {key}')
        reg = at(attach, read, rf'ldr\s+(w\d+), \[x0, #0x{offset:x}\]')[1]
        at(attach, store, rf'str\s+{reg}, \[x20, #0x{field:x}\]')
    init = bodies['cfg_parse']
    at(init, 0xc70, r'str\s+x9, \[x21, #0x1c\]!')
    ref = re.search(r'(?m)^0*16ed48\s+R_AARCH64_ABS64\s+\.rodata\+0x([0-9a-f]+)$', section[1])
    require(ref and rodata.startswith(b'dp_reo_dest_rings\0', int(ref[1], 16)), 'check REO count key')
    require(struct.unpack_from('<II8xII', rodata, 0x16ed50) == (0x110, 1, 4, 8), 'check REO count bounds')
    at(init, 0xce0, r'add\s+x12, x21, #0x10c')
    at(init, 0xcf0, r'movk\s+x17, #0x8, lsl #32')
    at(init, 0xd0c, r'str\s+x17, \[x12\]')
    at(attach, 0x3d9794, r'ldr\s+w8, \[x0, #0x110\]')
    at(attach, 0x3d979c, r'str\s+w8, \[x20, #0x24\]')
    cfg = bodies['dp_soc_cfg_attach']
    at(cfg, 0x3c7bcc, r'mov\s+w21, #0x30a0')
    at(cfg, 0x3c7c60, r'add\s+x20, x19, x21')
    at(cfg, 0x3c7ca8, r'ldr\s+w8, \[x0, #0x224\]')
    at(cfg, 0x3c7cac, r'cbz\s+w8, 0x3c7cec')
    at(cfg, 0x3c7ce4, r'add\s+x8, x8, #0x28')
    at(cfg, 0x3c7d04, r'add\s+x8, x8, #0x24')
    at(cfg, 0x3c7d0c, r'ldr\s+w8, \[x8\]')
    at(cfg, 0x3c7d10, r'strb\s+w8, \[x20\]')
    print('dp_reo_dest_rings: compiled default 8, range 4..8. Alternate count field +0x28.')
    at(bodies['cfg_psoc_get_values'], 0x28, r'add\s+x0, x8, #0x1c')
    # A W-register write clears X16's high half, which becomes the field at +0x150.
    at(init, 0xd98, r'add\s+x13, x21, #0x14c')
    at(init, 0xd9c, r'mov\s+w16, #0x2000')
    at(init, 0xdbc, r'str\s+x16, \[x13\]')
    threshold = int(at(init, 0xe50, r'mov\s+x10, #(0x[0-9a-f]+)')[1], 16)
    at(init, 0xe54, r'movk\s+x10, #0xa, lsl #32')
    at(init, 0xe6c, r'str\s+x10, \[x21, #0x210\]')
    size = int(at(init, 0xf48, r'mov\s+w11, #(0x[0-9a-f]+)')[1], 16)
    at(init, 0xf74, r'str\s+x11, \[x21, #0x290\]')
    require((threshold, size) == (32, 2048), 'review default RX configuration')
    print(f'Compiled defaults only: dp_pdev_lmac_ring=0, mon_drop_thresh={threshold}, dp_rx_buffer_size={size}')
    mlme = bodies['mlme_cfg_on_psoc_enable']
    for entry, name, src, dst, read, store, bounds in [
        (0x1764d0, 'gTxAggregationSize', 0x20c8, 0xb3c, 0x19a4a0, 0x19a4a8, (0, 1024)),
        (0x176598, 'gRxAggregationSize', 0x20dc, 0xb50, 0x19a4f0, 0x19a4f8, (1, 1024)),
        (0x174860, 'gMaxAmsduNum', 0x1cd8, 0x51e, 0x19a1cc, 0x19a1d4, (0, 15)),
    ]:
        ref = re.search(rf'(?m)^0*{entry:x}\s+R_AARCH64_ABS64\s+\.rodata\+0x([0-9a-f]+)$', section[1])
        require(ref and rodata.startswith(name.encode() + b'\0', int(ref[1], 16)), f'check name {name}')
        require(struct.unpack_from('<II8xII', rodata, entry + 8) == (src, 1, *bounds), f'check bounds {name}')
        at(mlme, read - 4, r'R_AARCH64_CALL26\s+cfg_psoc_get_values')
        at(mlme, read, rf'ldr\s+w8, \[x0, #0x{src:x}\]')
        at(mlme, store, rf'strb?\s+w8, \[x19, #0x{dst:x}\]')
    at(init, 0x1f90, r'mov\s+w8, #0x400')
    at(init, 0x1fa4, r'str\s+w8, \[x21, #0x20c8\]')
    at(init, 0x23a0, r'mov\s+w13, #0x100')
    at(init, 0x23b0, r'str\s+w13, \[x21, #0x20dc\]')
    at(init, 0x226c, r'mov\s+w8, #0x3')
    at(init, 0x2274, r'mov\s+w16, #0x1cd4')
    at(init, 0x2290, r'str\s+x8, \[x21, x16\]')
    print('Compiled MLME defaults: gTxAggregationSize=1024, gRxAggregationSize=256, gMaxAmsduNum=0')
    return threshold, size


def check_kiwi_selection(relocs, bodies, threshold, buffer_size):
    hal = bodies['hal_kiwi_attach']
    soc = bodies['dp_soc_attach_wifi3']
    be = bodies['dp_rxdma_ring_sel_cfg_be']
    cfg = bodies['htt_h2t_rx_ring_cfg']
    # cds_open passes dp_ol_if_ops through the attach argument at +0x18 into soc +0x8.
    at(bodies['cds_open'], 0x1dc338, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.data\+0xf0d8')
    at(bodies['cds_open'], 0x1dc34c, r'stp\s+x8, x10, \[sp, #0x20\]')
    bridge = bodies['wlan_dp_txrx_soc_attach']
    at(bridge, 0x18969c, r'mov\s+x23, x0')
    for call in (0x189738, 0x189798, 0x189868):
        at(bridge, call - 8, r'ldp\s+x8, x0, \[x23\]')
        at(bridge, call - 4, r'stp\s+x22, x8, \[sp, #0x10\]')
        at(bridge, call, r'R_AARCH64_CALL26\s+dp_soc_attach_wifi3')
    at(soc, 0x157e0, r'ldp\s+x26, x27, \[x20, #0x10\]')
    at(soc, 0x15988, r'stp\s+x27, x22, \[x19, #0x8\]')
    at(be, 0x3ba608, r'ldr\s+x8, \[x9, #0xc8\]')
    at(be, 0x3ba634, r'blr\s+x8')
    data = re.search(r'(?ms)^RELOCATION RECORDS FOR \[\.data\]:\s*(.*?)(?=^RELOCATION RECORDS FOR |\Z)', relocs)
    require(data and re.search(r'(?m)^0*f1a0\s+R_AARCH64_ABS64\s+cds_get_conparam$', data[1]),
            'check dp_ol_if_ops + 0xc8')
    for install, target, slot, caller, read in [
        (0x3dd2f0, 0x3e1e78, 0x3b0, be, 0x3ba6ac),
        (0x3dd300, 0x3e1e84, 0x3c8, be, 0x3ba670),
        (0x3dd3c0, 0x3e2508, 0x490, soc, 0x159b0),
        (0x3dd630, 0x3e2eb0, 0x728, be, 0x3ba5c0),
    ]:
        at(hal, install, rf'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x{target:x}')
        at(hal, install + 12, rf'str\s+x9, \[x8, #0x{slot:x}\]')
        at(caller, read, rf'ldr\s+x8, \[x8, #0x{slot:x}\]')
        at(caller, read + 28, r'blr\s+x8')
    sizes = bodies['hal_rx_get_tlv_size_generic_be']
    offsets = []
    for i, field in enumerate((0x4da, 0x4d8)):
        at(soc, 0x1588c - i * 16, rf'add\s+x{i}, x19, #0x{field:x}')
        desc_size = at(sizes, 0x3e2508 + i * 4, rf'mov\s+w{8 + i}, #(0x[0-9a-f]+)')
        offsets.append(int(desc_size[1], 16))
        at(sizes, 0x3e2510 + i * 4, rf'strh\s+w{8 + i}, \[x{i}\]')
        at(be, 0x3ba648 - i * 8, rf'add\s+x8, x19, #0x{field:x}')
    require(offsets == [272, 400], 'check Kiwi descriptor sizes')
    at(be, 0x3ba618, r'cbz\s+x8, 0x3ba648')
    at(be, 0x3ba638, r'cmp\s+w0, #0x4')
    at(be, 0x3ba63c, r'b.ne\s+0x3ba648')
    at(be, 0x3ba650, r'strh\s+wzr, \[sp, #0x1a\]')
    at(be, 0x3ba658, r'strh\s+w9, \[sp, #0x18\]')
    at(be, 0x3ba694, r'strh\s+w0, \[sp, #0x1e\]')
    at(be, 0x3ba6d0, r'strh\s+w0, \[sp, #0x20\]')
    at(bodies['hal_rx_msdu_end_offset_get_generic'], 0x3e1e78, r'mov\s+w0, wzr')
    at(bodies['hal_rx_mpdu_start_offset_get_generic'], 0x3e1e84, r'mov\s+w0, #0x90')
    for call in (0x3ba720, 0x3ba850):
        at(be, call - 12, r'mov\s+x5, sp')
        at(be, call - 8, r'mov\s+w3, #0xe')
        at(be, call, r'R_AARCH64_CALL26\s+htt_h2t_rx_ring_cfg')
    at(cfg, 0x4f80, r'mov\s+x22, x5')
    at(cfg, 0x4fe4, r'ldr\s+w27, \[x8, #0x290\]')
    at(cfg, 0x51dc, r'ldr\s+w9, \[x9, #0x20\]')
    at(cfg, 0x51e0, r'cbz\s+w9, 0x520c')
    at(cfg, 0x51ec, r'ldrb\s+w26, \[x8, #0x2\]')
    at(cfg, 0x520c, r'add\s+w26, w26, #0x1')
    at(cfg, 0x5220, r'cmp\s+w27, #0x0')
    at(cfg, 0x523c, r'and\s+w10, w10, #0x1000000')
    at(cfg, 0x5250, r'orr\s+w9, w9, w10, lsl #26')
    at(cfg, 0x5254, r'orr\s+w10, w9, #0x8000000')
    at(cfg, 0x5258, r'csel\s+w9, w9, w10, eq')
    at(bodies['wlan_cfg_rx_buffer_size'], 0x3da748, r'ldr\s+w0, \[x0, #0x84\]')
    at(be, 0x3ba700, r'and\s+w20, w20, #0xffff')
    at(cfg, 0x4f88, r'mov\s+w25, w4')
    at(cfg, 0x5268, r'orr\s+w8, w8, w25')
    at(cfg, 0x5c8c, r'str\s+wzr, \[x25, #0x2c\]!')
    at(cfg, 0x5c98, r'ldr\s+x8, \[x0, #0x5d8\]')
    at(bodies['dp_initialize_arch_ops_be'], 0x3b95e8, r'R_AARCH64_ADR_PREL_PG_HI21\s+dp_rx_word_mask_subscribe_be')
    at(bodies['dp_initialize_arch_ops_be'], 0x3b96a4, r'stp\s+x11, x12, \[x0, #0xf0\]')
    at(bodies['dp_rx_word_mask_subscribe_be'], 0x3be7b8, r'ret')
    at(cfg, 0x5cb8, r'cbz\s+w27, 0x5cd0')
    at(cfg, 0x5cc8, r'orr\s+w8, w8, w27')
    at(cfg, 0x5ccc, r'str\s+w8, \[x25\]')
    for i in range(7):
        at(cfg, 0x5c40 + 8 * i + 4 * (i // 2), rf'ldrh\s+w[89], \[x22, #0x{24 + 2 * i:x}\]')
    for i in range(3):
        at(cfg, 0x5c50 + 20 * i, rf'stp\s+w8, wzr, \[x24, #0x{28 + 4 * i:x}\]')

    # This specific Kiwi getter returns false. The alternative multicast bit is conditional.
    at(bodies['hal_rx_en_mcast_fp_data_filter_kiwi'], 0x3e2eb0, r'mov\s+w0, wzr')
    flags = int(at(be, 0x3ba5b8, r'mov\s+w9, #(0x[0-9a-f]+)')[1], 16)
    data_filter = int(at(be, 0x3ba5e0, r'mov\s+w8, #(0x[0-9a-f]+)')[1], 16)
    at(be, 0x3ba5e4, r'mov\s+w9, #0xc001')
    ctrl = int(at(be, 0x3ba5ec, r'mov\s+x10, #(0x[0-9a-f]+)')[1], 16)
    at(be, 0x3ba5f0, r'csel\s+x8, x9, x8, ne')
    at(be, 0x3ba5fc, r'stur\s+x10, \[sp, #0x4\]')
    at(be, 0x3ba604, r'str\s+w8, \[sp, #0xc\]')
    at(cfg, 0x5814, r'and\s+w10, w10, #0x1000000')
    at(cfg, 0x5a40, r'bfi\s+w9, w10, #18, #1')
    at(cfg, 0x5a50, r'and\s+w10, w10, #0x200000')
    at(cfg, 0x5a64, r'and\s+w10, w10, #0x1000000')
    at(cfg, 0x5bf8, r'and\s+w10, w8, #0x3f')
    at(cfg, 0x5c04, r'bfi\s+w10, w9, #7, #7')
    # Reconstruct only the active filter branch, never invent bytes for untouched tail words.
    require(flags == 0x400d and ctrl == 1 << 40 and data_filter == 0x8001, 'review BE filter inputs')
    w4 = (ctrl >> 16) & 0x1000000
    w5 = ((data_filter >> 14) & 1) << 18 | (data_filter << 6) & 0x200000 | (data_filter << 21) & 0x1000000
    w6 = (flags & 0x3f) | ((flags >> 7) & 0x40) | ((flags & 0x1fc0) << 1)
    require((w4, w5, w6) == (0x01000000, 0x00200000, 0xd), 'review Kiwi RX filter words')
    headers = [0x0c | radio << 8 | 1 << 26 | bool(threshold) << 27 for radio in (1, 2)]
    print(f'Defaults, HAL flag bit 3 clear: W0={headers[0]:08x}/{headers[1]:08x} '
          f'W1={buffer_size:08x} W11={threshold:08x}')
    for offset in offsets:
        words = (0, 0, w4, w5, w6, offset, 144 << 16, 0, 0)
        print(f'Kiwi cds_get_conparam {"== 4" if offset == 400 else "!= 4"} W2..W10: '
              + ' '.join(f'{word:08x}' for word in words))

    # In the BE caller the optional monitor fields from 0x30 through 0x43 are cleared.
    at(be, 0x3ba590, r'str\s+wzr, \[sp, #0x40\]')
    at(be, 0x3ba594, r'stp\s+xzr, xzr, \[sp, #0x30\]')
    reg = bodies['dp_mon_register_feature_ops_2_0']
    for install, name, slot, read, call in [
        (0x499964, 'dp_rx_mon_enable_set', 0x330, 0x517c, 0x51a4),
        (0x49997c, 'dp_rx_mon_pkt_tlv_offset_subscribe', 0x350, 0x5d58, 0x5d7c),
        (0x499988, 'dp_rx_mon_enable_mpdu_logging', 0x358, 0x5ce4, 0x5d0c),
        (0x4999ac, 'dp_rx_mon_enable_fpmo', 0x360, 0x5dc4, 0x5dec),
    ]:
        at(reg, install, rf'R_AARCH64_ADR_PREL_PG_HI21\s+{name}')
        at(reg, install + 8, rf'str\s+x\d+, \[x8, #0x{slot:x}\]')
        at(cfg, read, rf'ldr\s+x8, \[x8, #0x{slot:x}\]')
        at(cfg, call, r'blr\s+x8')
    at(cfg, 0x5d40, r'str\s+wzr, \[x0, #0x40\]!')
    at(cfg, 0x5dac, r'str\s+wzr, \[x24, #0x50\]!')
    at(bodies['dp_rx_mon_enable_set'], 0x49a004, r'ldur\s+w8, \[x1, #0x36\]')
    at(bodies['dp_rx_mon_pkt_tlv_offset_subscribe'], 0x49a150, r'ldrh\s+w8, \[x20, #0x34\]')
    at(bodies['dp_rx_mon_enable_mpdu_logging'], 0x49a02c, r'ldur\s+w8, \[x1, #0x36\]')
    fpmo = bodies['dp_rx_mon_enable_fpmo']
    at(fpmo, 0x49a1bc, r'ldrb\s+w8, \[x1, #0x38\]')
    at(fpmo, 0x49a1c0, r'tbnz\s+w8, #0x0, 0x49a1cc')
    at(fpmo, 0x49a1c4, r'str\s+wzr, \[x0, #0x4\]')
    print('Kiwi RX offsets: packet 272 (callback 4: 400), header 0, MPDU 144, MSDU 0')
    print('RX selection +0x50 cleared; +0x54 cleared only on monitor 2.0 targets (32/35/39), unwritten on Kiwi (monitor 1.0)')


def check_kiwi_monitor_and_target_attach(symbols, data, rodata, relocs, bodies):
    """Verify Kiwi monitor 1.0 selection, exhaustive HTT wire store coverage, HAL flag/threshold scope, and target attach order."""
    # 1. hal_attach -> hal_kiwi_attach target_type mask {31, 34, 37} vs dp_mon_ops_register monitor_ops_1_0 vs 2_0.
    hal_att = bodies['hal_attach']
    at(hal_att, 0x3d5e00, r'cmp\s+w8, #0x25')
    at(hal_att, 0x3d5e10, r'mov\s+x10, #0x80000000')
    at(hal_att, 0x3d5e18, r'movk\s+x10, #0x24, lsl #32')
    at(hal_att, 0x3d5e2c, r'R_AARCH64_CALL26\s+hal_kiwi_attach')
    kiwi_types = [t for t in range(0x26) if (0x2480000000 >> t) & 1]
    require(kiwi_types == [31, 34, 37], f'check Kiwi hal_attach target_type set: {kiwi_types}')

    mon_reg = bodies['dp_mon_ops_register']
    at(mon_reg, 0x494640, r'cmp\s+w5, #0x27')
    at(mon_reg, 0x494650, r'mov\s+x9, #0xffb00000')
    at(mon_reg, 0x494658, r'movk\s+x9, #0x76, lsl #32')
    at(mon_reg, 0x494664, r'R_AARCH64_ADR_PREL_PG_HI21\s+monitor_ops_1_0')
    at(mon_reg, 0x4946b0, r'R_AARCH64_ADR_PREL_PG_HI21\s+dp_mon_htt_srng_setup_1_0')
    at(mon_reg, 0x494674, r'R_AARCH64_ADR_PREL_PG_HI21\s+dp_mon_pdev_htt_srng_setup_2_0')
    at(mon_reg, 0x4946b8, r'stp\s+x9, x10, \[x8, #0xd0\]')
    at(mon_reg, 0x494754, r'R_AARCH64_ADR_PREL_PG_HI21\s+dp_rx_mon_hdr_length_set')
    at(mon_reg, 0x49475c, r'str\s+x9, \[x8, #0x338\]')
    at(mon_reg, 0x49478c, r'mov\s+x9, #0x8900000000')
    at(mon_reg, 0x49479c, r'R_AARCH64_ADR_PREL_PG_HI21\s+monitor_ops_2_0')
    mask1 = 0x76ffb00000
    mask2 = 0x8900000000
    require(all((mask1 >> t) & 1 for t in kiwi_types) and not any((mask2 >> t) & 1 for t in kiwi_types),
            'Kiwi targets must match monitor_ops_1_0, not monitor_ops_2_0')

    # Verify monitor_ops_1_0+0x370 == dp_mon_register_feature_ops_1_0 (.text+0x48afac) and dp_mon_soc_attach invokes it.
    require(re.search(r'(?m)^0*4cd20\s+[^\n]*\.data\s+[^\n]*\smonitor_ops_1_0$', symbols), 'check monitor_ops_1_0')
    require(re.search(r'(?m)^0*48afac\s+[^\n]*\.text\s+[^\n]*\sdp_mon_register_feature_ops_1_0$', symbols),
            'check dp_mon_register_feature_ops_1_0')
    data_relocs = re.search(r'(?ms)^RELOCATION RECORDS FOR \[\.data\]:\s*(.*?)(?=^RELOCATION RECORDS FOR |\Z)', relocs)
    require(data_relocs and re.search(r'(?m)^0*4d090\s+R_AARCH64_ABS64\s+\.text\+0x48afac$', data_relocs[1]),
            'check monitor_ops_1_0+0x370 relocation')
    mon_att = bodies['dp_mon_soc_attach']
    at(mon_att, 0x494d70, r'R_AARCH64_CALL26\s+dp_mon_ops_register')
    at(mon_att, 0x494ea8, r'ldr\s+x8, \[x8, #0x370\]')
    at(mon_att, 0x494ecc, r'blr\s+x8')

    # dp_mon_register_feature_ops_1_0 zeroes all RX-selection monitor slots except +0x338 (hdr_length) and +0x3e8 (ret).
    feat1 = bodies['dp_mon_register_feature_ops_1_0']
    for off, slot in [(0x48b014, 0x330), (0x48b018, 0x340), (0x48b030, 0x348),
                      (0x48b034, 0x350), (0x48b058, 0x358), (0x48b088, 0x360)]:
        at(feat1, off, rf'str\s+xzr, \[x8, #0x{slot:x}\]')
    at(feat1, 0x48b0e8, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x48b600')
    at(feat1, 0x48b0f0, r'str\s+x9, \[x8, #0x3e8\]')
    at(bodies['dp_mon_mac_filter_set'], 0x48b600, r'ret')
    hdr_len = bodies['dp_rx_mon_hdr_length_set']
    at(hdr_len, 0x4961b4, r'tbnz\s+w8, #0xb, 0x4961dc')
    at(hdr_len, 0x4961c0, r'and\s+w8, w8, #0xe000000')
    print('Kiwi monitor ops: target_type in {31,34,37} -> monitor_ops_1_0 -> feature_ops_1_0 '
          '(+0x330/+0x340/+0x348/+0x350/+0x358/+0x360 NULL, +0x3e8 ret)')

    # 2. Exhaustive store-offset audit for htt_srng_setup (56 B, W13 unwritten) and htt_h2t_rx_ring_cfg (112 B on Kiwi).
    srng_body = bodies['htt_srng_setup']
    srng_stores = re.findall(r'(?m)^\s*[0-9a-f]+:\s+(str|stp)\s+[^,\n]+,\s*(?:[^,\n]+,\s*)?\[x25(?:,\s*#0x([0-9a-f]+))?\]',
                             srng_body)
    require(srng_stores, 'expected stores to x25 in htt_srng_setup')
    srng_written_words = set()
    for op, imm in srng_stores:
        off = int(imm, 16) if imm else 0
        srng_written_words.add(off // 4)
        if op == 'stp':
            srng_written_words.add(off // 4 + 1)
    require(srng_written_words == set(range(13)) and 13 not in srng_written_words,
            f'check htt_srng_setup written words: {sorted(srng_written_words)}')

    rx_body = bodies['htt_h2t_rx_ring_cfg']
    rx_written_words = set()
    for line in rx_body.splitlines():
        m = re.match(r'^\s*([0-9a-f]+):\s+(str|stp)\s+[^,\n]+,\s*(?:[^,\n]+,\s*)?\[x(24|25|0)(?:,\s*#0x([0-9a-f]+))?\]', line)
        if not m:
            continue
        addr = int(m[1], 16)
        if addr >= 0x5e30:  # HTC control-block setup after skb payload stores
            continue
        off = int(m[4], 16) if m[4] else 0
        if m[3] == '25' and addr == 0x5ccc:  # post-indexed x25 = payload + 0x2c
            off = 0x2c
        rx_written_words.add(off // 4)
        if m[2] == 'stp':
            rx_written_words.add(off // 4 + 1)
    # Note: W1 (+0x04), W2 (+0x08), W4 (+0x10), W5 (+0x14) are written via post-indexed x21/x23/x25 aliases;
    # the crucial invariant is that NO store anywhere touches W12..W15 (+0x30..+0x3f), W17..W19 (+0x44..+0x4f), or W21..W27 (+0x54..+0x6f).
    unwritten_kiwi_words = set(range(12, 16)) | set(range(17, 20)) | set(range(21, 28))
    require(rx_written_words.isdisjoint(unwritten_kiwi_words) and {16, 20}.issubset(rx_written_words),
            f'check htt_h2t_rx_ring_cfg Kiwi store map: {sorted(rx_written_words)}')
    print('Exhaustive store audit: htt_srng_setup writes W0..W12 only (W13 unwritten); '
          'htt_h2t_rx_ring_cfg on Kiwi leaves W12..W15, W17..W19, W21..W27 unwritten')

    # 3. Runtime threshold override scope + HAL 17 monitor status cfg + HAL flags bits 3..5 never set.
    thresh = bodies['dp_srng_configure_interrupt_thresholds']
    at(thresh, 0xc74c, r'cmp\s+w2, #0xd')
    at(thresh, 0xc754, r'cbnz\s+w2, 0xc78c')
    at(thresh, 0xc770, r'cmp\s+w9, w3')
    at(thresh, 0xc774, r'b\.ne\s+0xc78c')
    # Confirm HAL 17 (RXDMA_MONITOR_STATUS) compiled thresholds and geometry.
    require(re.search(r'(?m)^0*100a8\s+[^\n]*\.data\s+0*c\s+wlan_srng_rxdma_monitor_status_cfg$', symbols),
            'check wlan_srng_rxdma_monitor_status_cfg')
    mon_cfg = struct.unpack_from('<III', data, 0x100a8)
    require(mon_cfg == (512, 1, 128), f'check monitor status cfg: {mon_cfg}')
    hal17_words = struct.unpack_from('<H', data, 0x10df0 + 36 * 17 + 6)[0]
    require(hal17_words == 2, f'check HAL 17 entry_words: {hal17_words}')
    require((((512 >> 3) << 16) | (1 * hal17_words), 128 * hal17_words) == (0x00400002, 0x100),
            'check HAL 17 W11/W12')

    # Check HAL flags bits 3, 4, 5 (0x08, 0x10, 0x20) are never OR'd in SRNG init/MSI/threshold/HAL setup.
    for fn in ('dp_srng_init_idx', 'dp_srng_msi_setup', 'dp_srng_configure_interrupt_thresholds', 'hal_srng_setup_idx'):
        bad_orrs = re.findall(r'(?m)^\s*[0-9a-f]+:\s+orr\s+w\d+,\s*w\d+,\s*#0x(?:8|10|20|18|28|30|38)\b', bodies[fn])
        require(not bad_orrs, f'unexpected swap-bit OR in {fn}: {bad_orrs}')
    print('SRNG overrides: INI only applies to HAL 0 (REO_DST) and HAL 13 (WBM2SW); HAL 14/15/17 use static table; '
          'HAL flags bits 3..5 never set')

    # 4. dp_soc_attach_target_wifi3 call order, IPA/rxdma1/mon_status conditions, and port Level 7 omission check.
    attach = bodies['dp_soc_attach_target_wifi3']
    at(attach, 0x16d00, r'R_AARCH64_CALL26\s+htt_soc_attach_target')
    at(attach, 0x16d38, r'R_AARCH64_CALL26\s+htt_srng_setup')
    at(attach, 0x16d50, r'R_AARCH64_CALL26\s+htt_srng_setup')
    at(attach, 0x16d58, r'ldr\s+x8, \[x8, #0x28\]')
    require(re.search(r'(?m)^0*f100\s+R_AARCH64_ABS64\s+policy_mgr_is_dp_hw_dbs_capable$', data_relocs[1]),
            'check dp_ol_if_ops+0x28')
    at(attach, 0x16e94, r'R_AARCH64_CALL26\s+htt_srng_setup')
    at(attach, 0x16eac, r'R_AARCH64_CALL26\s+dp_htt_setup_rxdma_err_dst_ring')
    at(attach, 0x16ec0, r'ldr\s+x8, \[x25, #0xd0\]')
    at(attach, 0x16ef0, r'blr\s+x8')
    at(attach, 0x16ef8, r'ldr\s+x8, \[x25, #0xd8\]')
    at(attach, 0x16f28, r'blr\s+x8')
    at(attach, 0x17084, r'ldr\s+x8, \[x19, #0x550\]')
    at(attach, 0x170a4, r'blr\s+x8')
    # Refill ring count (soc+0x4679=1), IPA-gated refill2 (cfg+0x218), rxdma1_enable=0 (cfg+0x271), mon status count (cfg+0x313=2).
    at(bodies['dp_soc_cfg_attach_be'], 0x3ba93c, r'mov\s+w10, #0x4679')
    at(bodies['dp_soc_cfg_attach_be'], 0x3ba958, r'strb\s+w8, \[x19, x10\]')
    at(bodies['wlan_cfg_soc_attach'], 0x3d9df4, r'R_AARCH64_CALL26\s+ipa_get_pld_enable')
    at(bodies['wlan_cfg_soc_attach'], 0x3d9e20, r'strb\s+w4, \[x20, #0x218\]')
    at(bodies['wlan_cfg_soc_attach'], 0x3d9e44, r'strb\s+wzr, \[x20, #0x218\]')
    at(bodies['wlan_cfg_soc_attach'], 0x3d9e74, r'mov\s+w8, #0x2')
    at(bodies['wlan_cfg_soc_attach'], 0x3d9e88, r'strb\s+w8, \[x20, #0x313\]')
    at(bodies['dp_pdev_attach_wifi3'], 0x188fc, r'ldrb\s+w9, \[x8, #0x218\]')
    at(bodies['dp_pdev_attach_wifi3'], 0x18918, r'R_AARCH64_CALL26\s+dp_srng_alloc')
    cfg_att = bodies['dp_soc_cfg_attach']
    at(cfg_att, 0x3c7be8, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x1d3a14')
    at(cfg_att, 0x3c7c58, r'strb\s+wzr, \[x8, #0x271\]')
    for t in kiwi_types:
        jt_target = 0x3c7c00 + 4 * rodata[0x1d3a14 + (t - 0x14)]
        require(jt_target == 0x3c7c54, f'check dp_soc_cfg_attach rxdma1_enable clear for target {t}: {jt_target:#x}')
    at(bodies['dp_mon_htt_dest_srng_setup'], 0x48f8ec, r'ldrb\s+w8, \[x8, #0x271\]')
    at(bodies['dp_mon_htt_dest_srng_setup'], 0x48f8f0, r'cbz\s+w8, 0x48f938')
    at(bodies['dp_mon_htt_srng_setup_1_0'], 0x48a968, r'mov\s+w3, #0x11')
    at(bodies['dp_mon_htt_srng_setup_1_0'], 0x48a96c, r'R_AARCH64_CALL26\s+htt_srng_setup')
    # Verify port observation: PianoWifi.cpp only calls level8Selection() inside level8Turn(), and every level8Turn() call requires gArgs.level >= 8.
    driver = (WIFI / 'PianoWifi.cpp').read_text()
    sel_calls = re.findall(r'\blevel8Selection\s*\(', driver)
    turn_lines = [line.strip() for line in driver.splitlines() if 'level8Turn(' in line and not line.strip().startswith('//')]
    require(len(sel_calls) == 2 and turn_lines and
            all(l.startswith('bool level8Turn(') or 'gArgs.level >= 8' in l for l in turn_lines),
            f'review PianoWifi.cpp level8Selection/level8Turn gating: {len(sel_calls)}, {turn_lines}')
    print('Target attach order: htt_ver(0x00) -> refill0(HAL14) -> [IPA refill2] -> per-MAC(buf HAL14, err HAL15, mon_status HAL17) -> rx_sel(0x0c); '
          'rxdma1_enable=0 skips HAL 16/18/19; port Level 6 can send 0x0c before Level 7 handoff (l6rxsel)')


def replay_reo_pack(body, count):
    """Evaluate only the pinned Kiwi selector packing routine. Reject unknown instructions."""
    instructions = {int(addr, 16): ' '.join(op.split()) for addr, op in
                    re.findall(r'(?m)^[ \t]*([0-9a-f]+):[ \t]+([^\n]+)', body)}
    inputs = [1, 2, 3, 7, 8, 9, 0, 0]
    regs, out = {'w1': count}, {}
    pc, equal = 0x3e2098, False
    for _ in range(64):
        op = instructions.get(pc, '')
        pc += 4
        if m := re.fullmatch(r'cmp w1, #0x([0-9a-f]+)', op):
            equal = regs['w1'] == int(m[1], 16)
        elif m := re.match(r'b(?:\.(eq|ne))? 0x([0-9a-f]+)\b', op):
            if not m[1] or equal == (m[1] == 'eq'):
                pc = int(m[2], 16)
        elif m := re.fullmatch(r'ld[pr] (w\d+), (?:(w\d+), )?\[x0(?:, #0x([0-9a-f]+))?\]', op):
            index = int(m[3] or '0', 16) // 4
            regs[m[1]] = inputs[index]
            if m[2]:
                regs[m[2]] = inputs[index + 1]
        elif m := re.fullmatch(r'lsl (w\d+), (w\d+), #(\d+)', op):
            regs[m[1]] = regs[m[2]] << int(m[3])
        elif m := re.fullmatch(r'orr (w\d+), (w\d+), (w\d+)(?:, lsl #(\d+))?', op):
            regs[m[1]] = regs[m[2]] | (regs[m[3]] << int(m[4] or '0'))
        elif m := re.fullmatch(r'str (w\d+), \[x([23])\]', op):
            out[m[2]] = regs[m[1]] & 0xffffffff
        elif op == 'ret':
            require(set(out) == {'2', '3'}, 'missing Kiwi REO output')
            return out['2'], out['3']
        else:
            raise ValueError(f'check REO packing instruction at {pc - 4:#x}: {op}')
    raise ValueError('REO packing replay did not return')


def check_rx_ownership(bodies):
    attach = bodies['dp_soc_attach_be']
    at(attach, 0x3b992c, r'mov\s+w8, #0x4644')
    at(attach, 0x3b9934, r'add\s+x21, x19, x8')
    base = int(at(attach, 0x3b9938, r'mov\s+w8, #(0x[0-9a-f]+)')[1], 16)
    at(attach, 0x3b995c, r'str\s+w8, \[x21\]')
    pool = bodies['dp_rx_pdev_desc_pool_init']
    at(pool, 0x2be48, r'mov\s+w8, #0x4644')
    at(pool, 0x2be54, r'add\s+x8, x19, x8')
    at(pool, 0x2be70, r'ldrb\s+w14, \[x8\]')
    at(pool, 0x2be84, r'add\s+w11, w14, #0x1')
    at(pool, 0x2be88, r'strb\s+w9, \[x8, #0x4c\]!')
    at(pool, 0x2be90, r'sturb\s+w11, \[x8, #-0x4\]')
    fill = bodies['__dp_rx_buffers_replenish']
    at(fill, 0x2733c, r'mov\s+x22, x3')
    at(fill, 0x27640, r'ldrb\s+w3, \[x22, #0x48\]')
    at(fill, 0x27650, r'ldr\s+x8, \[x8, #0x590\]')
    at(fill, 0x2766c, r'blr\s+x8')
    ops = bodies['hal_hw_txrx_default_ops_attach_be']
    at(ops, 0x3d3584, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3d3884')
    at(ops, 0x3d3590, r'str\s+x10, \[x9, #0x590\]')
    put = bodies['hal_rxdma_buff_addr_info_set_be']
    at(put, 0x3d3884, r'ubfx\s+x8, x1, #32, #8')
    at(put, 0x3d3888, r'orr\s+w8, w8, w2, lsl #12')
    at(put, 0x3d388c, r'bfi\s+w8, w3, #8, #4')
    at(put, 0x3d3890, r'stp\s+w1, w8, \[x0\]')
    at(ops, 0x3d3574, r'R_AARCH64_ADR_PREL_PG_HI21\s+hal_rx_ret_buf_manager_get_be')
    at(ops, 0x3d3580, r'str\s+x10, \[x9, #0x570\]')
    get = bodies['hal_rx_ret_buf_manager_get_be']
    at(get, 0x3d31c0, r'ldrb\s+w8, \[x0, #0x5\]')
    at(get, 0x3d31c4, r'and\s+w0, w8, #0xf')
    sanity = bodies['dp_rx_desc_sanity']
    at(sanity, 0x27094, r'ldr\s+x8, \[x8, #0x570\]')
    at(sanity, 0x270b4, r'mov\s+w8, #0x4644')
    at(sanity, 0x270c0, r'add\s+w10, w8, #0x1')
    at(sanity, 0x270c4, r'add\s+w8, w8, #0x3')
    at(sanity, 0x270cc, r'ccmp\s+w8, w9, #0x4, ne')
    at(sanity, 0x270d0, r'b.ne\s+0x270ec')
    require(base == 5, 'review BE return manager base')
    print(f'BE RX pool RBM={base + 1}, descriptor sanity accepts {base + 1}/{base + 3}')

    # The REO selector is independent of the manager in the buffer address descriptor.
    remap = bodies['dp_reo_remap_config']
    at(remap, 0x3c3928, r'mov\s+w9, #0x30a0')
    at(remap, 0x3c3930, r'add\s+x23, x0, x9')
    at(remap, 0x3c3934, r'mov\s+x9, #0x8')
    at(remap, 0x3c3950, r'movk\s+x9, #0x9, lsl #32')
    at(remap, 0x3c395c, r'ldrh\s+w4, \[x23, #0x15a8\]')
    at(remap, 0x3c3960, r'stp\s+x9, xzr, \[sp, #0x18\]')
    at(remap, 0x3c3968, r'cbz\s+w4, 0x3c39bc')
    at(remap, 0x3c396c, r'cmp\s+w4, #0x1')
    at(remap, 0x3c3990, r'ldrb\s+w9, \[x23\]')
    at(remap, 0x3c3994, r'sub\s+w1, w9, #0x2')
    at(remap, 0x3c39d0, r'ldrb\s+w9, \[x23\]')
    at(remap, 0x3c39d4, r'tst\s+w0, #0x1')
    at(remap, 0x3c39d8, r'mov\s+w10, #-0x2')
    at(remap, 0x3c39dc, r'cinc\s+w10, w10, eq')
    at(remap, 0x3c39e8, r'add\s+w1, w10, w9')
    at(remap, 0x3c39f4, r'ldr\s+x8, \[x8, #0x410\]')
    at(remap, 0x3c3938, r'mov\s+x10, #0x1')
    at(remap, 0x3c3948, r'mov\s+x8, #0x3')
    at(remap, 0x3c3954, r'movk\s+x8, #0x7, lsl #32')
    at(remap, 0x3c3958, r'movk\s+x10, #0x2, lsl #32')
    at(remap, 0x3c3964, r'stp\s+x10, x8, \[sp, #0x8\]')
    at(remap, 0x3c3998, r'ldr\s+x8, \[x8, #0x410\]')
    at(bodies['hal_kiwi_attach'], 0x3dd350, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3e2098')
    at(bodies['hal_kiwi_attach'], 0x3dd35c, r'str\s+x9, \[x8, #0x410\]')
    pack = bodies['hal_compute_reo_remap_ix2_ix3_kiwi']
    at(pack, 0x3e2098, r'cmp\s+w1, #0x4')
    at(pack, 0x3e209c, r'b.eq\s+0x3e2114')
    for start in (0x3e2114, 0x3e2140):
        at(pack, start, r'ldp\s+w8, w9, \[x0\]')
        at(pack, start + 4, r'ldp\s+w11, w12, \[x0, #0x8\]')
        at(pack, start + 8, r'lsl\s+w10, w8, #16')
        for i, shift in enumerate((4, 20, 8, 24, 12, 28)):
            at(pack, start + 12 + 4 * i, rf'orr\s+w\d+, w\d+, w\d+, lsl #{shift}')
    at(pack, 0x3e213c, r'str\s+w8, \[x2\]')
    at(pack, 0x3e2218, r'str\s+w8, \[x3\]')
    value = sum(n << (4 * i) for i, n in enumerate((1, 2, 3, 7) * 2))
    print(f'Kiwi four-destination branch only: IX2/IX3={value:08x}, selectors 1/2/3/7')
    for count, expected in [(4, (value, value)), (6, (0x21987321, 0x73219873)),
                            (7, (0x21321321, 0x13213213)), (8, (0x00987321, 0x00987321))]:
        words = replay_reo_pack(pack, count)
        require(words == expected, f'review Kiwi packing for argument {count}: {words}')
        print(f'Kiwi pack argument {count}: IX2={words[0]:08x} IX3={words[1]:08x}')


def check_service_map(bodies):
    ready = bodies['wma_rx_service_ready_event']
    at(ready, 0x398a4c, r'mov\s+w8, #0x103d')
    at(ready, 0x398a50, r'add\s+x24, x20, x8')
    at(ready, 0x398b20, r'mov\s+w1, #0xa0')
    at(ready, 0x398b28, r'R_AARCH64_CALL26\s+wmi_service_enabled')
    at(ready, 0x398b2c, r'and\s+w8, w0, #0x1')
    at(ready, 0x398b38, r'strb\s+w8, \[x24, #0x2\]')
    enabled = bodies['wmi_service_enabled']
    at(enabled, 0x121cd4, r'ldr\s+x8, \[x0, #0x310\]')
    at(enabled, 0x121cd8, r'ldr\s+w1, \[x8, w4, uxtw #2\]')
    table = bodies['wmi_tlv_attach']
    at(table, 0x1476cc, r'ldr\s+x8, \[x19, #0x310\]')
    hw = (WIFI / 'WifiHw.h').read_text()
    for internal, load, store, symbol in [(0xa0, 0x147a4c, 0x147a70, 'kWmiSvcNssChain'),
                                          (0xf6, 0x147cfc, 0x147d20, 'kWmiSvcAggrFlag')]:
        wire = int(at(table, load, r'mov\s+x10, #(0x[0-9a-f]+)')[1], 16)
        at(table, load + (8 if internal == 0xa0 else 4), r'movk\s+x10, #0x[0-9a-f]+, lsl #32')
        at(table, store, rf'str\s+x10, \[x8, #0x{4 * internal:x}\]')
        require(re.search(rf'\b{symbol}\s*=\s*{wire}\b', hw), f'check port bit for {symbol}')
        print(f'Kiwi service {internal:#x} -> wire {wire} ({symbol})')
    save = bodies['save_ext_service_bitmap_tlv']
    at(save, 0x13aa2c, r'add\s+x1, x21, #0x8')
    at(save, 0x13aa30, r'mov\s+w2, #0x10')
    at(save, 0x13aa34, r'R_AARCH64_CALL26\s+qdf_mem_copy')
    at(save, 0x13aac4, r'ldr\s+x1, \[x19, #0x10\]')
    test = bodies['is_service_enabled_tlv']
    at(test, 0x13aba4, r'sub\s+w10, w4, #0x100')
    at(test, 0x13abac, r'cmp\s+w10, w8')
    at(test, 0x13ac20, r'sub\s+w12, w4, #0x80')
    at(test, 0x13ac58, r'ldr\s+w9, \[x9, w10, uxtw #2\]')


def check_diagnostic_event(bodies):
    classify = bodies['is_diag_event_tlv']
    at(classify, 0x13fa00, r'sub\s+w8, w0, #0x1d, lsl #12')
    at(classify, 0x13fa04, r'cmp\s+w8, #0x11')
    at(classify, 0x13fa08, r'cset\s+w0, eq')
    table = bodies['wmi_tlv_attach']
    at(table, 0x14708c, r'mov\s+w13, #0xd002')
    at(table, 0x147094, r'movk\s+w13, #0x1, lsl #16')
    init = bodies['dbglog_init']
    # Two adjacent diagnostic registrations have different payload layouts.
    for load, store, reg, offset, handler, wire in [
        (0x147108, 0x14711c, 16, 0x406a54, 0x408fcc, 0x1d00d),
        (0x147128, 0x147140, 17, 0x406a74, 0x40909c, 0x1d011),
    ]:
        index = int(at(init, offset + 12, r'mov\s+w1, #(0x[0-9a-f]+)')[1], 16)
        at(init, offset, rf'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x{handler:x}')
        at(init, offset + 24, r'R_AARCH64_CALL26\s+wmi_register_event_handler_with_ctx\.llvm\.\d+')
        delta = int(at(table, load, rf'add\s+w{reg}, w13, #(0x[0-9a-f]+)')[1], 16)
        at(table, store, rf'str\s+w{reg}, \[x8, #0x{index * 4:x}\]')
        require(0x1d002 + delta == wire, f'review debug event {index:#x}')
    at(bodies['fw_diag_data_event_handler'], 0x408ff4, r'add\s+x1, x10, #0xc')
    diag = bodies['diag_fw_handler']
    at(diag, 0x4090ec, r'ldr\s+x8, \[x20\]')
    at(diag, 0x4090f0, r'ldr\s+w19, \[x20, #0x8\]')
    at(diag, 0x4090f8, r'cbz\s+w10, 0x409208')
    at(diag, 0x409208, r'cmp\s+w19, #0x7')
    at(diag, 0x409210, r'ldrb\s+w10, \[x8, #0x7\]')
    at(diag, 0x409214, r'cbnz\s+w10, 0x4090fc')
    at(diag, 0x409218, r'cmp\s+w19, #0xb')
    at(diag, 0x409220, r'ldrh\s+w10, \[x8, #0xa\]')
    at(diag, 0x409224, r'cbnz\s+w10, 0x4090fc')
    at(diag, 0x409228, r'cmp\s+w19, #0xf')
    at(diag, 0x40922c, r'b.hi\s+0x409374')
    at(diag, 0x409374, r'ldr\s+w10, \[x8, #0xc\]')
    at(diag, 0x40937c, r'R_AARCH64_LDST32_ABS_LO12_NC\s+\.bss\+0x1c8f30')
    at(diag, 0x40918c, r'cmp\s+w19, #0x5dd')
    at(diag, 0x409190, r'b.hs\s+0x409384')
    at(diag, 0x409314, r'R_AARCH64_CALL26\s+nl_srv_bcast')
    require('kWmiEvtDiag = 0x1d011' in (WIFI / 'WifiHw.h').read_text(), 'review diagnostic ID')
    print('0x1d011 -> diag_fw_handler, 0x1d00d -> fw_diag_data_event_handler. No assertion inferred from ID.')


def check_mac_id(bodies):
    at(bodies['wmi_save_service_bitmap'], 0x121b98, r'ldr\s+x8, \[x8, #0x8c8\]')
    save = bodies['save_service_bitmap_tlv']
    at(save, 0x13a978, r'ldr\s+x0, \[x21, #0x18d0\]')
    at(save, 0x13a99c, r'ldr\s+x1, \[x20, #0x20\]')
    at(save, 0x13a9a0, r'mov\s+w2, #0x80')
    at(save, 0x13a9a4, r'R_AARCH64_CALL26\s+qdf_mem_copy')
    ready = bodies['wma_rx_service_ready_event']
    at(ready, 0x3985e4, r'ldr\s+x19, \[x8, #0xad8\]')
    internal = int(at(ready, 0x398a00, r'mov\s+w1, #(0x[0-9a-f]+)')[1], 16)
    at(ready, 0x398a04, r'R_AARCH64_CALL26\s+wmi_service_enabled')
    at(ready, 0x398a08, r'mov\s+w8, #0x7')
    at(ready, 0x398a0c, r'and\s+w9, w0, #0x1')
    at(ready, 0x398a28, r'str\s+w8, \[x19, #0x140\]')
    at(ready, 0x398a2c, r'str\s+w9, \[x19, #0x13c\]')
    table = bodies['wmi_tlv_attach']
    at(table, 0x1479b0, r'mov\s+x11, #0x62')
    wire = int(at(table, 0x1479b8, r'movk\s+x11, #(0x[0-9a-f]+), lsl #32')[1], 16)
    at(table, 0x1479d4, rf'stp\s+x11, x12, \[x8, #0x{internal * 4 - 4:x}\]')
    at(bodies['wmi_service_enabled'], 0x121d1c, r'ldr\s+x8, \[x8, #0x8d8\]')
    test = bodies['is_service_enabled_tlv']
    at(test, 0x13ab7c, r'ldr\s+x8, \[x10, #0x18d0\]')
    at(test, 0x13ac40, r'lsr\s+w10, w4, #2')
    at(test, 0x13ac44, r'cmp\s+w4, #0x7f')
    at(test, 0x13ac48, r'mov\s+w13, #0x3')
    at(test, 0x13ac4c, r'csel\s+w10, w12, w10, hi')
    at(test, 0x13ac50, r'csel\s+x9, x9, x8, hi')
    at(test, 0x13ac54, r'csel\s+w8, w11, w13, hi')
    at(test, 0x13ac5c, r'and\s+w8, w8, w4')
    at(test, 0x13ac60, r'lsr\s+w8, w9, w8')
    at(test, 0x13ac64, r'and\s+w0, w8, #0x1')
    # Both the SERVICE_READY writer and the start-response reader address the same target resource.
    at(bodies['lmac_get_tgt_res_cfg'], 0x93f68, r'ldr\s+x8, \[x0, #0xad8\]')
    at(bodies['lmac_get_tgt_res_cfg'], 0x93f70, r'add\s+x0, x8, #0x40')
    handler = bodies['wma_vdev_start_resp_handler']
    at(handler, 0x380914, r'R_AARCH64_CALL26\s+lmac_get_tgt_res_cfg')
    at(handler, 0x380934, r'mov\s+x25, x0')
    at(handler, 0x3809ac, r'ldr\s+w9, \[x25, #0xfc\]')
    at(handler, 0x3809b4, r'cbz\s+w9, 0x3809c0')
    at(handler, 0x3809b8, r'cbz\s+w8, 0x380c78')
    at(handler, 0x3809bc, r'sub\s+w8, w8, #0x1')
    init = bodies['init_cmd_send_tlv']
    at(init, 0x13b1f8, r'ldr\s+x8, \[x21\]')
    at(init, 0x13b1fc, r'ldr\s+w9, \[x8\]')
    at(init, 0x13b200, r'str\s+w9, \[x28, #0x24\]')
    at(init, 0x13b364, r'ldr\s+w9, \[x8, #0xfc\]')
    at(init, 0x13b368, r'str\s+w9, \[x28, #0xf8\]')
    at(init, 0x13b36c, r'ldr\s+w9, \[x8, #0x100\]')
    at(init, 0x13b370, r'str\s+w9, \[x28, #0xfc\]')
    index = (0xf8 - 0x24) // 4
    hw = (WIFI / 'WifiHw.h').read_text()
    wmi = (WIFI / 'WifiWmi.h').read_text()
    require(wire < 128 and f'kWmiSvcUsePdevId = {wire};' in hw, 'review PDEV service index')
    require('baseService(kWmiSvcUsePdevId)' in wmi and 'wmiGet(bitmap, bit / 4)' in wmi and
            '1u << (bit % 4)' in wmi, 'review base bitmap decoding')
    require('uint32_t w53 = kWmiCfgUsePdevId' in wmi and f'wmiPut(cfg, {index}, w53)' in wmi and
            'kWmiCfgUsePdevId = 0,' in hw, 'review INIT MAC ID field')
    print(f'Kiwi {internal:#x} -> SERVICE_READY {wire} (W{wire // 4} bit {wire % 4}) -> INIT W{index} '
          'and start MAC ID conversion. Port sends zero; W54 static closure checked separately.')


def check_pdev_routes(bodies, symbols, relocs):
    table = bodies['wmi_tlv_attach']
    at(table, 0x146e94, r'R_AARCH64_ADR_PREL_PG_HI21\s+tlv_ops')
    at(table, 0x146eac, r'str\s+x9, \[x0, #0x2f8\]')
    base = re.search(r'(?m)^([0-9a-f]+)\s+[^\n]*\.data\s+[^\n]*\stlv_ops$', symbols)
    data = re.search(r'(?ms)^RELOCATION RECORDS FOR \[\.data\]:\s*(.*?)(?=^RELOCATION RECORDS FOR |\Z)', relocs)
    require(base and data, 'check Kiwi tlv_ops table')
    for slot, target in [(0x88, 0x12fa3c), (0x130, 0x131694), (0x1f0, 0x133f8c), (0x8c8, 0x13a958), (0x8d8, 0x13ab68), (0x8e0, 0x13ad3c),
                         (0x918, 0x13b16c), (0xca8, 0x13e6bc), (0xcc0, 0x13e9f4), (0xe00, 0x1419e0), (0xe08, 0x1419f0),
                         (0xe28, 0x141a1c), (0xf18, 0x143224)]:
        offset = int(base[1], 16) + slot
        require(re.search(rf'(?m)^0*{offset:x}\s+R_AARCH64_ABS64\s+\.text\+0x{target:x}$', data[1]),
                f'check initial tlv_ops slot {slot:#x}')
    legacy = bodies['convert_host_pdev_id_to_target_pdev_id_legacy']
    at(legacy, 0x1419e0, r'cmp\s+w1, #0xff')
    at(legacy, 0x1419e4, r'csel\s+w0, wzr, w1, eq')
    convert = bodies['convert_host_pdev_id_to_target_pdev_id']
    at(convert, 0x141a28, r'cmp\s+w1, #0x2')
    at(convert, 0x141a2c, r'b.hi\s+0x141a4c')
    at(convert, 0x141a30, r'mov\s+w8, #0x1dfc')
    at(convert, 0x141a3c, r'cbz\s+w8, 0x141a54')
    at(convert, 0x141a40, r'ldr\s+x8, \[x0, #0x378\]')
    at(convert, 0x141a44, r'ldr\s+w0, \[x8, w1, uxtw #2\]')
    at(convert, 0x141a4c, r'mov\s+w0, wzr')
    at(convert, 0x141a5c, r'add\s+w0, w1, #0x1')
    # The optional callback replaces the legacy slot. Its existence does not prove activation.
    api = bodies['wmi_pdev_id_conversion_enable']
    at(api, 0x1285e4, r'cbnz\s+w8, 0x12860c')
    at(api, 0x1285ec, r'ldr\s+x8, \[x8, #0xf18\]')
    at(api, 0x128608, r'blr\s+x8')
    enable = bodies['wmi_tlv_pdev_id_conversion_enable']
    at(enable, 0x143334, r'mov\s+w9, #0x1dfc')
    at(enable, 0x14333c, r'strb\s+w8, \[x10, x9\]')
    at(enable, 0x14334c, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x141a1c')
    at(enable, 0x143358, r'str\s+x9, \[x8, #0xe00\]')
    for name, read, slot, store, reg, word in [
        ('send_vdev_create_cmd_tlv', 0x12faec, 0xe00, 0x12fb0c, 25, 6),
        ('send_scan_chan_list_cmd_tlv', 0x134190, 0xe00, 0x1341b4, 21, 2),
        ('send_set_country_cmd_tlv', 0x1418f8, 0xe28, 0x141924, 23, 0),
    ]:
        at(bodies[name], read, rf'ldr\s+x8, \[x8, #0x{slot:x}\]')
        at(bodies[name], read + 28, r'blr\s+x8')
        at(bodies[name], store, rf'str\s+w0, \[x{reg}, #0x{4 + 4 * word:x}\]')
    param = bodies['send_pdev_param_cmd_tlv']
    at(param, 0x131488, r'mov\s+w9, #0xe00')
    at(param, 0x13149c, r'ldrb\s+w8, \[x22, #0x8\]')
    at(param, 0x1314a0, r'cmp\s+w8, #0x0')
    at(param, 0x1314a4, r'mov\s+w8, #0xe28')
    at(param, 0x1314a8, r'csel\s+x8, x9, x8, eq')
    at(param, 0x1314b0, r'ldr\s+x8, \[x9, x8\]')
    at(param, 0x1314cc, r'blr\s+x8')
    at(param, 0x1314d0, r'stp\s+w0, w21, \[x24, #0x4\]')
    print('PDEV converters: CREATE/CHAN_LIST +0xe00, COUNTRY +0xe28, SET_PARAM selects by flag.')


def check_pdev_inputs(bodies, relocs):
    # WMA registers TLV type zero. This passes the wrapper's guard but does not invoke the optional converter.
    opened = bodies['wma_open']
    at(opened, 0x394ce8, r'mov\s+x24, x0')
    at(opened, 0x394cf0, r'R_AARCH64_ADR_PREL_PG_HI21\s+wmi_tlv_attach')
    at(opened, 0x394cf8, r'str\s+wzr, \[x0, #0x8\]')
    at(opened, 0x394d08, r'mov\s+w0, wzr')
    at(opened, 0x394d14, r'mov\s+x1, x24')
    at(bodies['wmi_unified_attach'], 0x127860, r'mov\s+x21, x1')
    at(bodies['wmi_unified_attach'], 0x127930, r'ldr\s+w8, \[x21, #0x8\]')
    at(bodies['wmi_unified_attach'], 0x127934, r'str\s+w8, \[x19, #0x2f4\]')
    at(bodies['wmi_pdev_id_conversion_enable'], 0x1285e0, r'ldr\s+w8, \[x0, #0x2f4\]')
    targets = re.findall(r'(?m)R_AARCH64_(?:CALL26|JUMP26)\s+(\S+)', relocs)
    require(not {'wmi_pdev_id_conversion_enable', '.text+0x1285d4', '.text+0x143224'}.intersection(targets),
            'review new direct PDEV conversion enable caller')
    attach = bodies['wlan_objmgr_psoc_pdev_attach']
    at(attach, 0xb5974, r'mov\s+x21, x1')
    at(attach, 0xb59b4, r'tbnz\s+w8, #0x0, 0xb5a60')
    at(attach, 0xb59d0, r'strb\s+wzr, \[x21, #0x28\]')
    get_id = bodies['wlan_get_pdev_id_from_vdev_id']
    at(get_id, 0xc51d8, r'ldr\s+x8, \[x0, #0xd0\]')
    at(get_id, 0xc51e0, r'ldrb\s+w20, \[x8, #0x28\]')
    create = bodies['vdev_mgr_create_send']
    at(create, 0xdc070, r'ldr\s+x9, \[x8, #0xd0\]')
    at(create, 0xdc098, r'ldrb\s+w9, \[x9, #0x28\]')
    at(create, 0xdc0a8, r'stp\s+w9, w11, \[sp, #0x18\]')
    at(create, 0xdc0cc, r'add\s+x1, sp, #0x8')
    reg = bodies['target_if_vdev_mgr_register_tx_ops']
    at(reg, 0x9aa3c, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x9ac3c')
    at(reg, 0x9aa44, r'str\s+x9, \[x8, #0x4f8\]')
    at(bodies['tgt_vdev_mgr_create_send'], 0xdfaa8, r'ldr\s+x8, \[x8, #0x4f8\]')
    at(bodies['tgt_vdev_mgr_create_send'], 0xdfad0, r'blr\s+x8')
    at(bodies['target_if_vdev_mgr_create_send'], 0x9ac70, r'mov\s+x21, x1')
    at(bodies['target_if_vdev_mgr_create_send'], 0x9accc, r'mov\s+x2, x21')
    at(bodies['wmi_unified_vdev_create_send'], 0x11f1ac, r'ldr\s+x8, \[x8, #0x88\]')
    at(bodies['send_vdev_create_cmd_tlv'], 0x12fa64, r'mov\s+x22, x2')
    at(bodies['send_vdev_create_cmd_tlv'], 0x12fae8, r'ldr\s+w1, \[x22, #0x10\]')
    scan = bodies['wma_update_channel_list']
    at(scan, 0x3a88c8, r'mov\s+w2, wzr')
    at(scan, 0x3a88cc, r'mov\s+x19, x0')
    at(scan, 0x3a88d0, r'R_AARCH64_CALL26\s+qdf_mem_set')
    at(scan, 0x3a8910, r'strh\s+w8, \[x19, #0x4\]')
    at(scan, 0x3a8918, r'strb\s+w9, \[x19, #0x7\]')
    at(scan, 0x3a8940, r'add\s+x24, x19, #0x28')
    at(scan, 0x3a8ad8, r'mov\s+x1, x19')
    at(bodies['wmi_unified_scan_chan_list_cmd_send'], 0x11fff4, r'ldr\s+x8, \[x8, #0x1f0\]')
    at(bodies['send_scan_chan_list_cmd_tlv'], 0x134188, r'ldr\s+w1, \[x19\]')
    print('First PDEV attach and channel list input: 0. No direct enable call relocation in this module.')


def check_init_chain_masks(bodies):
    # The defaults set during open occupy resource offsets +0x20 and +0x24.
    opened = bodies['wma_open']
    at(opened, 0x394d5c, r'ldr\s+x24, \[x20, #0xad8\]')
    at(opened, 0x394e00, r'add\s+x24, x24, #0x40')
    at(opened, 0x394e0c, r'mov\s+x1, x24')
    at(opened, 0x394e14, r'R_AARCH64_CALL26\s+\.text\+0x395ba0')
    default = bodies['wma_set_default_tgt_config']
    at(default, 0x395bb8, r'mov\s+x19, x1')
    at(default, 0x395c24, r'mov\s+x22, x19')
    at(default, 0x395c40, r'movk\s+x10, #0x7, lsl #32')
    at(default, 0x395c4c, r'mov\s+x8, #0x7')
    at(default, 0x395c58, r'str\s+x9, \[x22, #0x70\]!')
    at(default, 0x395c60, r'stur\s+x10, \[x22, #-0x54\]')
    at(default, 0x395c64, r'stur\s+x8, \[x22, #-0x4c\]')
    # The fixed event's W9 is at +0x28 including the header. It reaches target +0x298 + 8.
    ready = bodies['init_deinit_service_ready_event_handler']
    at(ready, 0x94784, r'ldr\s+x20, \[x0, #0xad8\]')
    at(ready, 0x947ec, r'add\s+x2, x20, #0x298')
    at(ready, 0x947f8, r'R_AARCH64_CALL26\s+init_deinit_populate_target_cap')
    at(bodies['wmi_get_target_cap_from_service_ready'], 0x121d58, r'ldr\s+x8, \[x8, #0x8e0\]')
    extract = bodies['extract_service_ready_tlv']
    at(extract, 0x13ad48, r'ldr\s+x8, \[x1\]')
    at(extract, 0x13ad68, r'ldr\s+w9, \[x8, #0x28\]')
    at(extract, 0x13ad6c, r'str\s+w9, \[x2, #0x8\]')
    at(ready, 0x94cbc, r'blr\s+x8')
    at(ready, 0x94cc4, r'mov\s+x1, x20')
    at(ready, 0x94cc8, r'R_AARCH64_CALL26\s+init_deinit_chainmask_config')
    masks = bodies['init_deinit_chainmask_config']
    at(masks, 0x97a48, r'ldr\s+w9, \[x1, #0x2a0\]')
    at(masks, 0x97a4c, r'mov\s+w8, #-0x1')
    at(masks, 0x97a50, r'lsl\s+w8, w8, w9')
    at(masks, 0x97a54, r'mvn\s+w8, w8')
    at(masks, 0x97a58, r'stp\s+w8, w8, \[x1, #0x60\]')
    init = bodies['init_cmd_send_tlv']
    for word, load in [(7, 0x13b234), (8, 0x13b23c)]:
        at(init, load, rf'ldr\s+w9, \[x8, #{0x60 - 0x40 + 4 * (word - 7):#x}\]')
        at(init, load + 4, rf'str\s+w9, \[x28, #{0x24 + 4 * word:#x}\]')
    print('INIT W7/W8: open defaults 7, SERVICE_READY W9 -> (1 << chains) - 1 before EXT. Two chains give 3.')


def check_init_peer_metadata(bodies):
    # EXT2 W7 -> target +0x28 +0x388 +0x28 -> resource +0x171 -> INIT W67[5:4].
    event = bodies['init_deinit_service_ext2_ready_event_handler']
    at(event, 0x95a98, r'add\s+x25, x19, #0x28')
    at(event, 0x95aa4, r'mov\s+x2, x25')
    at(bodies['init_deinit_populate_service_ready_ext2_param'], 0x96390, r'add\s+x2, x2, #0x388')
    at(bodies['wmi_extract_service_ready_ext2'], 0x123270, r'ldr\s+x8, \[x8, #0xca8\]')
    extract = bodies['extract_service_ready_ext2_tlv']
    at(extract, 0x13e6d8, r'ldr\s+x21, \[x1\]')
    at(extract, 0x13e6e4, r'mov\s+x19, x2')
    at(extract, 0x13e7a8, r'ldrb\s+w10, \[x21, #0x20\]')
    at(extract, 0x13e7c0, r'and\s+w10, w10, #0x3')
    at(extract, 0x13e7c8, r'strb\s+w10, \[x19, #0x28\]')
    table = bodies['wmi_tlv_attach']
    at(table, 0x147d7c, r'mov\s+x13, #0x16d')
    at(table, 0x147d9c, r'movk\s+x13, #0x16c, lsl #32')
    at(table, 0x147de0, r'add\s+x12, x8, #0x484')
    at(table, 0x147df0, r'str\s+x13, \[x12\]')
    prepare = bodies['init_deinit_prepare_send_init_cmd']
    at(prepare, 0x93d74, r'mov\s+w1, #0x121')
    at(prepare, 0x93d78, r'R_AARCH64_CALL26\s+wmi_service_enabled')
    at(prepare, 0x93d7c, r'tbz\s+w0, #0x0, 0x93d88')
    at(prepare, 0x93d80, r'mov\s+w8, #0x2')
    at(prepare, 0x93d84, r'b\s+0x93d8c')
    at(prepare, 0x93d88, r'ldrb\s+w8, \[x20, #0x3d8\]')
    at(prepare, 0x93d8c, r'strb\s+w8, \[x20, #0x1b1\]')
    init = bodies['init_cmd_send_tlv']
    at(init, 0x13b6d0, r'ldrb\s+w11, \[x8, #0x171\]')
    at(init, 0x13b6d4, r'bfi\s+w10, w11, #4, #2')
    at(init, 0x13b6d8, r'str\s+w10, \[x28, #0x130\]')
    print('INIT W67[5:4] takes EXT2 W7[1:0] unless service 365 selects version 2.')


def check_init_callbacks(bodies, symbols, code, relocs):
    # Signature matches narrow the search. A matching function is not evidence of an installed callback.
    functions = [(int(addr, 16), name) for addr, name in re.findall(
        r'(?m)^([0-9a-f]+)\s+\w+\s+F\s+\.text\s+[0-9a-f]+\s+(\S+)$', symbols)]
    prepare = bodies['init_deinit_prepare_send_init_cmd']
    ext = bodies['init_deinit_service_ext_ready_event_handler']
    for body, offset, slot, expected in [(prepare, 0x93c5c, 0x40, 5), (prepare, 0x93c94, 0x48, 5),
                                         (prepare, 0x93e70, 0, 1), (ext, 0x951c4, 0x60, 3)]:
        low = int(at(body, offset, r'movk\s+w17, #(0x[0-9a-f]+)')[1], 16)
        high = int(at(body, offset + 4, r'movk\s+w17, #(0x[0-9a-f]+), lsl #16')[1], 16)
        tag = struct.pack('<I', low | high << 16)
        matches = [(addr, name) for addr, name in functions if addr >= 4 and code[addr-4:addr] == tag]
        require(len(matches) == expected, f'review callback candidates for {slot:#x}')
        for addr, name in matches:
            require(not re.search(rf'(?m)R_AARCH64_ABS64\s+(?:{re.escape(name)}|\.text\+{addr:#x})$', relocs),
                    f'check static pointer to {name}')
        print(f'Callback {slot:#x}: {len(matches)} type matches, no direct ABS64 binding to those symbols.')


def check_extension_order(bodies, rodata):
    table = bodies['wmi_tlv_attach']
    hw = (WIFI / 'WifiHw.h').read_text()
    at(table, 0x1478d8, r'mov\s+w10, #0xdc')
    at(table, 0x1478ec, r'str\s+w10, \[x8, #0x2f4\]')
    # Both service queries have explicit wait/send branches with independent log strings.
    for handler, service, wire, query, wait, send, jump, init, label in [
        ('init_deinit_service_ready_event_handler', 0x5c, 77, 0x94ee4, 0x94ef0, 0x94f60, 0x94f0c, 0x94f90, 'EXT'),
        ('init_deinit_service_ext_ready_event_handler', 0xbd, 220, 0x95314, 0x95328, 0x95348, 0x95344, 0x95374, 'EXT2'),
    ]:
        body = bodies[handler]
        call = wait - 8
        at(body, query, rf'mov\s+w1, #{service:#x}')
        at(body, call, r'R_AARCH64_CALL26\s+wmi_service_enabled')
        at(body, call + 4, rf'tbz\s+w0, #0x0, {send:#x}')
        at(body, jump, rf'b\s+{init + 4:#x}')
        at(body, init, r'R_AARCH64_CALL26\s+init_deinit_prepare_send_init_cmd')
        for address, text in [(wait, f'Wait for {label} message'), (send, f'No {label} message, send init command')]:
            pos = int(at(body, address, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+(0x[0-9a-f]+)')[1], 16)
            require(text.encode() in rodata[pos:pos + 80].split(b'\0', 1)[0], f'check {label} gate')
        require(re.search(rf'kWmiSvcReady{label.title()}\s*=\s*{wire}\b', hw), f'check {label} service')
    ext2 = bodies['init_deinit_service_ext2_ready_event_handler']
    at(ext2, 0x95aa8, r'R_AARCH64_CALL26\s+init_deinit_populate_service_ready_ext2_param')
    at(ext2, 0x95ab0, r'cbnz\s+w0, 0x95c1c')
    at(ext2, 0x95dd0, r'R_AARCH64_CALL26\s+init_deinit_prepare_send_init_cmd')
    print('INIT wait path: base service 77 -> EXT, service 220 -> EXT2. EXT2 parser failure branches away.')


def check_preferred_mode(bodies, rodata):
    mode = bodies['init_deinit_populate_hw_mode_capability']
    at(mode, 0x965b4, r'ldr\s+w22, \[x2, #0x328\]')
    at(mode, 0x965c4, r'cmp\s+w22, #0x5')
    at(mode, 0x965c8, r'b.lo\s+0x965f4')
    at(mode, 0x96640, r'str\s+w8, \[x19, #0x15e0\]')
    at(mode, 0x966f8, r'stur\s+w8, \[x23, #-0x2c\]')
    for cmp, reg in [(0x96714, 22), (0x96720, 8), (0x9672c, 8)]:
        at(mode, cmp, rf'cmp\s+w{reg}, #0x1')
        at(mode, cmp + 4, r'b.ne\s+0x96754')
    at(mode, 0x96728, r'ldr\s+w8, \[x19, #0x15f0\]')
    at(mode, 0x96738, r'mov\s+w1, #0x55')
    at(mode, 0x9673c, r'R_AARCH64_CALL26\s+wmi_service_enabled')
    at(mode, 0x96744, r'tbnz\s+w0, #0x0, 0x96754')
    at(mode, 0x96748, r'mov\s+w8, #0xc')
    at(mode, 0x9674c, r'str\s+w8, \[x19, #0x1e8\]')
    at(mode, 0x96758, r'ldr\s+w28, \[x19, #0x1e8\]')
    at(mode, 0x9675c, r'cmp\s+w28, #0xb')
    at(mode, 0x96760, r'b.eq\s+0x9668c')
    at(mode, 0x96764, r'cmp\s+w28, #0xc')
    at(mode, 0x96768, r'b.ne\s+0x967a4')
    at(mode, 0x96788, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x1dc938')
    at(mode, 0x96790, r'ldrb\s+w8, \[x9, w8, uxtw\]')
    at(mode, 0x96794, r'ldrb\s+w9, \[x9, x28\]')
    at(mode, 0x96798, r'cmp\s+w8, w9')
    at(mode, 0x9679c, r'b.hi\s+0x96674')
    at(mode, 0x967a8, r'cmp\s+w28, w8')
    at(mode, 0x967cc, r'cmp\s+w8, #0xc')
    at(mode, 0x967d0, r'b.ne\s+0x96800')
    at(mode, 0x967f8, r'str\s+w23, \[x19, #0x1e8\]')
    ranks = list(rodata[0x1dc938:0x1dc944])
    require(ranks == [6, 2, 5, 4, 1, 3, 7, 0, 8, 9, 10, 11], 'review mode ranking')
    require('kRank[] = {' + ', '.join(map(str, ranks)) + '}' in (WIFI / 'WifiWmi.h').read_text(),
            'check port capability ranking')
    ext = bodies['init_deinit_service_ext_ready_event_handler']
    at(ext, 0x9507c, r'R_AARCH64_CALL26\s+init_deinit_is_preferred_hw_mode_supported')
    at(ext, 0x951a0, r'ldr\s+x9, \[x20, #0x1678\]')
    at(ext, 0x951b0, r'ldr\s+x8, \[x9, #0x60\]')
    at(ext, 0x951d8, r'blr\s+x8')
    supported = bodies['init_deinit_is_preferred_hw_mode_supported']
    at(supported, 0x97ad4, r'cmp\s+w8, #0xb')
    at(supported, 0x97ad8, r'b.ne\s+0x97b10')
    at(supported, 0x97adc, r'mov\s+w0, #0x1')
    print('Preference 11 skips ranking. Preference 12 uses the priority table. EXT also checks callback +0x60.')


def check_init_inputs(bodies):
    alloc = bodies['target_if_alloc_psoc_tgt_info']
    at(alloc, 0x91278, r'mov\s+w0, #0x1680')
    at(alloc, 0x91288, r'mov\s+w9, #0xb')
    at(alloc, 0x91290, r'str\s+x0, \[x19, #0xad8\]')
    at(alloc, 0x91294, r'str\s+w9, \[x0, #0x1e8\]')
    # Internal service 92 is the upper lane at 0x16c + 4 in the service table.
    table = bodies['wmi_tlv_attach']
    at(table, 0x147898, r'add\s+x9, x8, #0x16c')
    at(table, 0x14789c, r'movk\s+x12, #0x4d, lsl #32')
    at(table, 0x1478b0, r'str\s+x12, \[x9\]')
    ext = bodies['init_deinit_is_service_ext_msg']
    at(ext, 0x97a78, r'mov\s+w1, #0x5c')
    at(ext, 0x97a84, r'tst\s+w0, #0x1')
    at(ext, 0x97a88, r'csel\s+w0, wzr, w8, ne')
    prepare = bodies['init_deinit_prepare_send_init_cmd']
    at(prepare, 0x93bb8, r'cbz\s+w0, 0x93c1c')
    at(prepare, 0x93c1c, r'ldr\s+w8, \[x20, #0x1e8\]')
    at(prepare, 0x93c20, r'mov\s+w9, #0xb')
    at(prepare, 0x93c30, r'cmp\s+w8, #0x0')
    at(prepare, 0x93c34, r'csel\s+w8, w9, w8, eq')
    at(prepare, 0x93c38, r'str\s+w8, \[sp, #0x18\]')
    # The last pointer-sized member of the target object can supply three optional callbacks.
    for load, slot, reg, call in [(0x93c40, 0x40, 9, 0x93c70), (0x93c78, 0x48, 8, 0x93ca8),
                                   (0x93e50, 0, 8, 0x93e84)]:
        at(prepare, load, r'ldr\s+x8, \[x20, #0x1678\]')
        at(prepare, load + 4, r'cbz\s+x8, 0x[0-9a-f]+')
        offset = f', #{slot:#x}' if slot else ''
        at(prepare, load + 8, rf'ldr\s+x{reg}, \[x8{offset}\]')
        at(prepare, load + 12, rf'cbz\s+x{reg}, 0x[0-9a-f]+')
        at(prepare, call, rf'blr\s+x{reg}')
    print('INIT: service 92 -> wire 77. Preferred mode initially 11. Optional callbacks checked in closure audit.')
    at(prepare, 0x93b90, r'add\s+x8, x1, #0x40')
    at(prepare, 0x93ba8, r'str\s+x8, \[sp\]')
    at(prepare, 0x93c3c, r'R_AARCH64_CALL26\s+init_deinit_derive_band_to_mac_param')
    at(prepare, 0x93ebc, r'mov\s+x1, sp')
    at(prepare, 0x93ec4, r'R_AARCH64_CALL26\s+wmi_unified_init_cmd_send')
    at(bodies['wmi_unified_init_cmd_send'], 0x121b4c, r'ldr\s+x8, \[x8, #0x918\]')
    bands = bodies['init_deinit_derive_band_to_mac_param']
    at(bands, 0x939f8, r'add\s+x22, x19, #0x28')
    at(bands, 0x93a34, r'ldr\s+w4, \[x26, #0x4\]')
    at(bands, 0x93a48, r'stur\s+w4, \[x22, #-0x8\]')
    init = bodies['init_cmd_send_tlv']
    at(init, 0x13b194, r'mov\s+x21, x1')
    at(init, 0x13b8d4, r'cmp\s+w8, #0xb')
    at(init, 0x13b8d8, r'b.eq\s+0x13ba18')
    at(init, 0x13b940, r'ldr\s+w1, \[x20, #0x20\]')
    at(init, 0x13b944, r'ldr\s+x8, \[x8, #0xe00\]')
    at(init, 0x13b960, r'blr\s+x8')
    at(init, 0x13b964, r'str\s+w0, \[x27, #0x4\]')
    # This only checks direct accesses at the known offsets. Calls and aliases may still modify the resource.
    for name in ('wma_rx_service_ready_ext_event', 'wma_rx_service_ready_ext2_event',
                 'init_deinit_service_ext_ready_event_handler', 'init_deinit_service_ext2_ready_event_handler',
                 'init_deinit_prepare_send_init_cmd'):
        require(not re.search(r'\b(?:str|stur|stp)\w*\s+[^\n]*, #0x140\]', bodies[name]), f'review W54 store in {name}')
    require(len(re.findall(r'\bstr\s+w\d+, \[x28, #0xfc\]', init)) == 1, 'review INIT W54 encoding')
    print('INIT: resource pointer +0x40, one direct W54 word store. Optional band map uses +0xe00.')


def check_mac_phy(bodies, rodata):
    at(bodies['wmi_extract_mac_phy_cap_service_ready_ext'], 0x1233a0, r'ldr\s+x8, \[x8, #0xcc0\]')
    extract = bodies['extract_mac_phy_cap_service_ready_ext_tlv']
    at(extract, 0x13eb10, r'mov\s+w11, #0xf0')
    at(extract, 0x13eb14, r'umaddl\s+x21, w10, w11, x9')
    at(extract, 0x13eb28, r'ldrb\s+w20, \[x21, #0x8\]')
    at(extract, 0x13eb2c, r'ldr\s+x8, \[x8, #0xe08\]')
    at(extract, 0x13eb30, r'mov\s+w1, w20')
    at(extract, 0x13eb4c, r'blr\s+x8')
    at(extract, 0x13eb50, r'str\s+w20, \[x19, #0xf8\]')
    at(extract, 0x13eb58, r'str\s+w0, \[x19, #0x4\]')
    at(bodies['convert_target_pdev_id_to_host_pdev_id_legacy'], 0x1419f0, r'mov\s+w0, w1')
    # Relate each TLV word to its decoded offset, then to the name used in stock WMA diagnostics.
    caps = bodies['wma_populate_soc_caps']
    he = (WIFI / 'WifiHe.h').read_text()
    for load, word, field, log, label, constant in [
        (0x13ec2c, 9, 0x2c, 0x39a084, b'vht_supp_mcs_2G', None),
        (0x13ec4c, 12, 0x3c, 0x39a09c, b'tx_chain_mask_2G', 'kMacPhyTxMask2g'),
        (0x13ec54, 13, 0x40, 0x39a0b4, b'rx_chain_mask_2G', 'kMacPhyRxMask2g'),
        (0x13ec9c, 20, 0x60, 0x39a12c, b'tx_chain_mask_5G', 'kMacPhyTxMask5g'),
        (0x13eca4, 21, 0x64, 0x39a144, b'rx_chain_mask_5G', 'kMacPhyRxMask5g'),
    ]:
        at(extract, load, rf'ldr\s+w8, \[x21, #0x{4 * (word + 1):x}\]')
        at(extract, load + 4, rf'str\s+w8, \[x19, #0x{field:x}\]')
        at(caps, log, rf'ldr\s+w3, \[x25, #0x{field:x}\]')
        pos = int(at(caps, log + 12, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+(0x[0-9a-f]+)')[1], 16)
        require(label in rodata[pos:pos + 80].split(b'\0', 1)[0], f'check MAC/PHY field W{word}')
        at(caps, log + 20, r'R_AARCH64_CALL26\s+qdf_trace_msg')
        if constant:
            require(re.search(rf'\b{constant}\s*=\s*{word}\b', he), f'check {constant}')
    rx = bodies['wma_get_rx_chainmask']
    at(rx, 0x39f398, r'tbz\s+w10, #0x0, 0x39f3a8')
    at(rx, 0x39f39c, r'ldr\s+w10, \[x9, #0x40\]')
    at(rx, 0x39f3a8, r'tbz\s+w10, #0x1, 0x39f37c')
    at(rx, 0x39f3ac, r'ldr\s+w10, \[x9, #0x64\]')
    print('MAC/PHY: target PDEV is the low byte of W1. TX/RX masks are W12/W13 and W20/W21.')


def check_start_response(bodies, rodata, relocs):
    reg = bodies['target_if_vdev_mgr_wmi_event_register']
    at(reg, 0x98f80, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x99538')
    at(reg, 0x98f8c, r'mov\s+w1, #0x7')
    at(reg, 0x98f98, r'R_AARCH64_CALL26\s+wmi_register_event_handler_with_ctx\.llvm\.\d+')
    at(bodies['wmi_tlv_attach'], 0x146ef8, r'mov\s+w7, #0x5001')
    at(bodies['wmi_tlv_attach'], 0x1472c4, r'stp\s+w4, w7, \[x8, #0x18\]')
    at(bodies['wmi_vdev_attach_tlv'], 0x148d20, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x148ec4')
    at(bodies['wmi_vdev_attach_tlv'], 0x148d28, r'str\s+x9, \[x8, #0xa40\]')
    at(bodies['wmi_extract_vdev_start_resp'], 0x148918, r'ldr\s+x8, \[x8, #0xa40\]')
    extract = bodies['extract_vdev_start_resp_tlv']
    at(extract, 0x148ee8, r'mov\s+w1, #0x28')
    # Source offsets include the four-byte TLV header. Host status and response type swap slots.
    for index, offset in enumerate((0x148ef4, 0x148efc, 0x148f04, 0x148f64, 0x148f70, 0x148f78,
                                    0x148f80, 0x148f88, 0x148f90, 0x148f98)):
        at(extract, offset, rf'ldr\s+w8, \[x20, #0x{4 * (index + 1):x}\]')
        if index >= 4:
            at(extract, offset + 4, rf'str\s+w8, \[x19, #0x{4 * index:x}\]')
    at(extract, 0x148f08, r'cmp\s+w8, #0x1')
    at(extract, 0x148f14, r'str\s+wzr, \[x19, #0xc\]')
    at(extract, 0x148f40, r'str\s+w8, \[x19, #0xc\]')
    at(extract, 0x148f6c, r'str\s+w8, \[x19, #0x8\]')
    target = bodies['target_if_vdev_mgr_start_response_handler']
    at(target, 0x995b0, r'R_AARCH64_CALL26\s+wmi_extract_vdev_start_resp')
    at(target, 0x99680, r'ldr\s+w8, \[sp, #0xc\]')
    at(target, 0x9968c, r'cmp\s+w8, #0x1')
    at(target, 0x99690, r'cset\s+w2, eq')
    at(target, 0x99694, r'R_AARCH64_CALL26\s+target_if_vdev_mgr_rsp_timer_stop')
    at(target, 0x99698, r'cbz\s+w0, 0x996f0')
    at(target, 0x99588, r'adds\s+x22, x21, #0x3e8')
    at(target, 0x99714, r'blr\s+x8')
    ops = bodies['tgt_vdev_mgr_register_rx_ops']
    at(ops, 0xdf384, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0xdf428')
    at(ops, 0xdf38c, r'str\s+x8, \[x0, #0x3e8\]')
    at(bodies['tgt_vdev_mgr_start_response_handler'], 0xdf47c, r'ldr\s+x8, \[x8, #0x98\]')
    require(re.search(r'(?m)^0*ef78\s+R_AARCH64_ABS64\s+\.text\+0x1a1c3c$', relocs), 'check sta_mlme_ops + 0x98')
    at(bodies['vdevmgr_vdev_start_rsp_handle'], 0x1a1c80, r'R_AARCH64_CALL26\s+wma_vdev_start_resp_handler')
    handler = bodies['wma_vdev_start_resp_handler']
    at(handler, 0x380994, r'ldr\s+w8, \[x19, #0x8\]')
    at(handler, 0x380998, r'cbnz\s+w8, 0x380a20')
    at(handler, 0x3809b0, r'ldr\s+w8, \[x19, #0x18\]')
    at(handler, 0x3809bc, r'sub\s+w8, w8, #0x1')
    at(handler, 0x3809f4, r'ldp\s+w5, w6, \[x19, #0x1c\]')
    at(handler, 0x3809f8, r'ldr\s+w7, \[x19, #0x10\]')
    at(handler, 0x380b00, r'ldr\s+w8, \[x19, #0x24\]')
    for insn, label in [(0x3809cc, b'tx ss=%d rx ss=%d chain mask=%d mac=%d'),
                        (0x380b08, b'Max allowed tx power')]:
        ref = at(handler, insn, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x([0-9a-f]+)')
        pos = int(ref[1], 16)
        require(label in rodata[pos:pos + 128].split(b'\0', 1)[0], 'check start response field names')
    at(handler, 0x380bb0, r'R_AARCH64_CALL26\s+mlme_is_chan_switch_in_progress')
    at(handler, 0x380bc0, r'R_AARCH64_CALL26\s+wma_handle_channel_switch_resp')
    at(handler, 0x380d98, r'R_AARCH64_CALL26\s+\.text\+0x380fb0')
    switch = bodies['wma_handle_channel_switch_resp']
    at(switch, 0x3803ac, r'ldr\s+w8, \[x19, #0xc\]')
    at(switch, 0x3803b0, r'cmp\s+w8, #0x1')
    at(switch, 0x380554, r'R_AARCH64_CALL26\s+wlan_vdev_mlme_sm_deliver_evt')
    cont = bodies['wma_sta_mlme_vdev_start_continue']
    at(cont, 0x3b0f2c, r'cmp\s+w0, #0x2')
    at(cont, 0x3b0f30, r'b.hs\s+0x3b0f58')
    at(cont, 0x3b0f3c, r'R_AARCH64_CALL26\s+lim_process_switch_channel_rsp')
    at(cont, 0x3b0f64, r'R_AARCH64_CALL26\s+lim_handle_add_bss_rsp')
    print('VDEV response 0x5001: ten extracted words, per-type timer, STA switch/add-BSS branches')


def check_management_rx(bodies, relocs):
    # WMI event index 14 and the TLV callback slot are independent tables.
    registration = bodies['wma_register_mgmt_frm_client']
    at(registration, 0x3a519c, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3a51f0')
    at(registration, 0x3a51a4, r'mov\s+w1, #0xe')
    at(registration, 0x3a51b0, r'R_AARCH64_CALL26\s+wmi_register_event_handler_with_ctx\.llvm\.\d+')
    table = bodies['wmi_tlv_attach']
    at(table, 0x146f40, r'mov\s+w12, #0x7001')
    at(table, 0x146f60, r'str\s+w12, \[x8, #0x38\]')
    at(bodies['wmi_extract_mgmt_rx_params'], 0x122560, r'ldr\s+x8, \[x8, #0xa78\]')
    require(re.search(r'(?m)^0*e3c0\s+R_AARCH64_ABS64\s+\.text\+0x13c6cc$', relocs), 'check tlv_ops + 0xa78')
    extract = bodies['extract_mgmt_rx_params_tlv']
    at(extract, 0x13c6fc, r'ldr\s+w8, \[x23, #0x18\]')
    at(extract, 0x13c700, r'tbnz\s+w8, #0x3, 0x13c828')
    at(extract, 0x13c74c, r'ldr\s+w8, \[x23, #0x14\]')
    at(extract, 0x13c758, r'b.ls\s+0x13c864')
    at(extract, 0x13c898, r'ldr\s+w8, \[x23, #0x44\]')
    at(extract, 0x13c8a0, r'ldr\s+w8, \[x23, #0x4\]')
    process = bodies['wma_mgmt_rx_process']
    at(process, 0x3a5348, r'cbnz\s+w8, 0x3a5364')
    at(process, 0x3a5354, r'R_AARCH64_CALL26\s+reg_legacy_chan_to_freq')
    at(process, 0x3a53ec, r'R_AARCH64_CALL26\s+\.text\+0x3a5b10')
    at(bodies['mgmt_txrx_rx_handler'], 0x3a5b2c, r'ldr\s+x8, \[x8, #0x8\]')
    ops = bodies['wlan_lmac_if_umac_rx_ops_register']
    at(ops, 0xc6910, r'R_AARCH64_ADR_PREL_PG_HI21\s+tgt_mgmt_txrx_rx_frame_handler')
    at(ops, 0xc691c, r'stp\s+x8, x9, \[x0\]')
    at(bodies['tgt_mgmt_txrx_rx_frame_handler'], 0xaa098, r'R_AARCH64_CALL26\s+\.text\+0xaa63c')
    at(bodies['wlan_mgmt_rx_beacon_rate_limit'], 0xaa660, r'cbz\s+w8, 0xaa6a4')
    at(bodies['pe_register_mgmt_rx_frm_callback'], 0x27faa0, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x27fb04')
    pe = bodies['pe_handle_mgmt_frame']
    at(pe, 0x27fc88, r'cmp\s+w8, #0x8')
    at(pe, 0x27fc90, r'cmp\s+w8, #0x5')
    at(pe, 0x27fca0, r'R_AARCH64_CALL26\s+\.text\+0x284dc4')
    at(pe, 0x27fca4, r'tbz\s+w0, #0x0, 0x27fcd0')
    at(pe, 0x27fd18, r'R_AARCH64_CALL26\s+sys_bbt_process_message_core')
    at(bodies['lim_fill_pe_session'], 0x2aa994, r'R_AARCH64_CALL26\s+lim_set_bcn_probe_filter')
    setup = bodies['lim_set_bcn_probe_filter']
    at(setup, 0x2cbfec, r'ldrb\s+w5, \[x1, #0x8\]')
    at(setup, 0x2cc058, r'mov\s+w10, #0x6')
    at(setup, 0x2cc05c, r'umaddl\s+x10, w5, w10, x0')
    at(setup, 0x2cc068, r'mov\s+w8, #0x5585')
    for i in range(6):
        at(setup, 0x2cc070 + 8 * i, rf'ldrb\s+w9, \[x1, #0x{24 + i:x}\]')
        at(setup, 0x2cc074 + 8 * i, rf'strb\s+w9, \[x8, #0x{i + 1:x}\]')
    at(bodies['pe_delete_session'], 0x2cd138, r'R_AARCH64_CALL26\s+lim_reset_bcn_probe_filter')
    reset = bodies['lim_reset_bcn_probe_filter']
    at(reset, 0x2cc184, r'mov\s+w9, #0x5586')
    at(reset, 0x2cc188, r'mov\s+w1, #0x6')
    at(reset, 0x2cc18c, r'mov\s+w2, wzr')
    at(reset, 0x2cc198, r'R_AARCH64_CALL26\s+qdf_mem_set')
    filt = bodies['pe_filter_bcn_probe_frame']
    at(filt, 0x284dc4, r'mov\s+w8, #0x5585')
    at(filt, 0x284dd4, r'ldrb\s+w9, \[x1, #0x10\]')
    at(filt, 0x284e28, r'ldrb\s+w11, \[x1, #0x15\]')
    at(filt, 0x284e34, r'mov\s+w0, #0x1')
    at(filt, 0x285030, r'mov\s+w0, wzr')
    # Firmware-side beacon filtering is conditional on switch state and a per-VDEV flag.
    pre = bodies['wma_pre_chan_switch_setup']
    at(pre, 0x3a9500, r'R_AARCH64_CALL26\s+wma_get_channel_switch_in_progress')
    at(pre, 0x3a9508, r'tbz\s+w0, #0x0, 0x3a9530')
    at(pre, 0x3a9514, r'ldrb\s+w8, \[x8, #0x168\]')
    at(pre, 0x3a9518, r'cbz\s+w8, 0x3a9530')
    at(pre, 0x3a952c, r'R_AARCH64_CALL26\s+wma_remove_beacon_filter')
    for fn, lo, hi, length, send in [('wma_add_beacon_filter', 0x38cce4, 0x38ccf4, 80, 0x38cd00),
                                     ('wma_remove_beacon_filter', 0x38cda4, 0x38cdc8, 8, 0x38cdd4)]:
        cmd = 0x2001 if fn == 'wma_add_beacon_filter' else 0x2002
        at(bodies[fn], lo, rf'mov\s+w3, #0x{cmd:x}')
        at(bodies[fn], hi, r'movk\s+w3, #0x1, lsl #16')
        at(bodies[fn], hi - 4, rf'mov\s+w2, #0x{length:x}')
        at(bodies[fn], send, r'R_AARCH64_CALL26\s+wmi_unified_cmd_send_fl')
    at(bodies['wma_add_beacon_filter'], 0x38cbcc, r'strb\s+w8, \[x21, #0x168\]')
    at(bodies['wma_sta_vdev_up_send'], 0x3b0e40, r'cbz\s+w8, 0x3b0e58')
    at(bodies['wma_sta_vdev_up_send'], 0x3b0e54, r'R_AARCH64_CALL26\s+wma_add_beacon_filter')
    print('Management RX: WMI 0x7001, frequency fallback, host BSSID filter and conditional beacon filter removal')


def check_join_sync(bodies):
    switch = bodies['lim_process_switch_channel_rsp']
    at(switch, 0x2a8000, r'mov\s+w10, #0x2')
    at(switch, 0x2a8020, r'stp\s+w10, w8, \[x20, #0x48\]')
    at(switch, 0x2a88a8, r'R_AARCH64_CALL26\s+tx_timer_activate')
    at(switch, 0x2a89c8, r'R_AARCH64_CALL26\s+lim_send_probe_req_mgmt_frame')
    at(switch, 0x2a89d0, r'R_AARCH64_CALL26\s+tx_timer_activate')
    at(bodies['lim_process_beacon_frame'], 0x29d3ec, r'R_AARCH64_CALL26\s+lim_check_and_announce_join_success')
    at(bodies['lim_process_probe_rsp_frame'], 0x2aa00c, r'R_AARCH64_CALL26\s+lim_check_and_announce_join_success')
    success = bodies['lim_check_and_announce_join_success']
    timeout = bodies['lim_process_join_failure_timeout']
    at(success, 0x28a6d0, r'cmp\s+w8, #0x2')
    at(success, 0x28a6e0, r'cmp\s+w8, #0x80')
    at(success, 0x28a6ec, r'R_AARCH64_CALL26\s+lim_is_null_ssid')
    at(success, 0x28a708, r'cmp\s+w9, #0x50')
    at(success, 0x28a724, r'R_AARCH64_CALL26\s+qdf_mem_cmp')
    at(timeout, 0x2a28dc, r'ldr\s+w4, \[x20, #0x48\]')
    at(timeout, 0x2a28e4, r'cmp\s+w4, #0x2')
    for body, first, message, dispatch in [(success, 0x28a7d0, 0x28a8fc, 0x28a910),
                                           (timeout, 0x2a28f4, 0x2a29e0, 0x2a29e4)]:
        for addr, timer in [(first, 2), (first + 12, 18)]:
            at(body, addr - 4, rf'mov\s+w1, #0x{timer:x}')
            at(body, addr, r'R_AARCH64_CALL26\s+lim_deactivate_and_change_timer')
        at(body, message, r'mov\s+w1, #0x3ed')
        at(body, dispatch, r'R_AARCH64_CALL26\s+lim_process_mlm_rsp_messages')
    cnf = bodies['lim_process_mlm_join_cnf']
    at(cnf, 0x2a48f0, r'cbnz\s+w22, 0x2a4908')
    at(cnf, 0x2a48fc, r'R_AARCH64_CALL26\s+lim_sta_send_add_bss_pre_assoc')
    print('Join synchronization branch: beacon/probe response, timers 2/18, result message 0x3ed')


def check_band_chains(rodata, relocs, bodies):
    section = re.search(r'(?ms)^RELOCATION RECORDS FOR \[\.rodata\]:\s*(.*?)(?=^RELOCATION RECORDS FOR |\Z)', relocs)
    require(section, 'missing band config relocations')
    mlme = bodies['mlme_cfg_on_psoc_enable']
    for i, (name, read, field) in enumerate([
        ('num_tx_chains_2g', 0x19ad18, 0xd5c), ('num_tx_chains_5g', 0x19ad28, 0xd60),
        ('num_rx_chains_2g', 0x19acf8, 0xd64), ('num_rx_chains_5g', 0x19ad08, 0xd68),
        ('tx_nss_5g', 0x19ad48, 0xd70), ('tx_nss_2g', 0x19ad38, 0xd6c),
        ('rx_nss_5g', 0x19ad68, 0xd78), ('rx_nss_2g', 0x19ad58, 0xd74),
    ]):
        entry, offset = 0x175e90 + i * 40, 0x2064 + i * 4
        ref = re.search(rf'(?m)^0*{entry:x}\s+R_AARCH64_ABS64\s+\.rodata\+0x([0-9a-f]+)$', section[1])
        require(ref and rodata.startswith(name.encode() + b'\0', int(ref[1], 16)), f'review {name}')
        require(struct.unpack_from('<II8xII', rodata, entry + 8) == (offset, 1, 0x1249249, 0x2492492), name)
        at(mlme, read, rf'ldr\s+w8, \[x0, #0x{offset:x}\]')
        at(mlme, read + 8, rf'str\s+w8, \[x19, #0x{field:x}\]')
    init = bodies['cfg_parse']
    at(init, 0x1ec4, r'mov\s+x14, #0x2492')
    at(init, 0x1ecc, r'movk\s+x14, #0x249, lsl #16')
    at(init, 0x1ed4, r'movk\s+x14, #0x2492, lsl #32')
    at(init, 0x1ee4, r'movk\s+x14, #0x249, lsl #48')
    for load, store, reg, offset in [(0x1ec8, 0x1ef0, 13, 0x2064), (0x1ed0, 0x1f24, 15, 0x206c),
                                     (0x1edc, 0x1ef8, 11, 0x2074), (0x1ee0, 0x1f00, 12, 0x207c)]:
        at(init, load, rf'mov\s+w{reg}, #0x{offset:x}')
        at(init, store, rf'str\s+x14, \[x21, x{reg}\]')
    populate = bodies['sme_populate_nss_chain_params']
    at(populate, 0x3454a0, r'add\s+x10, x25, #0xd5c')
    at(populate, 0x3454a4, r'lsl\s+x11, x22, #2')
    at(populate, 0x3455c0, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x1def50')
    at(populate, 0x3455cc, r'ldr\s+w28, \[x10, x9, lsl #2\]')
    require(struct.unpack_from('<16I', rodata, 0x1def50) == (0, 3, 9, 6, 0, 15, 0, 18, 21, 0, 0, 0, 0, 0, 0, 12),
            'check per-mode NSS shifts')
    at(populate, 0x3454c4, r'and\s+w13, w13, #0x7')
    at(populate, 0x3454cc, r'csel\s+w13, w13, w26, lo')
    at(populate, 0x345644, r'R_AARCH64_CALL26\s+wlan_coex_psoc_get_btc_chain_mode')
    at(populate, 0x345658, r'cset\s+w9, lo')
    print('NSS and chain settings: eight 2G/5G fields default to 0x02492492 before mode and coexistence limits')


def check_vdev_streams(bodies, rodata):
    # Follow both the initial configuration and the later MLME update to the per-band STA bytes.
    hdd = bodies['hdd_update_vdev_nss']
    at(hdd, 0x23042c, r'mov\s+w20, #0x1')
    at(hdd, 0x230430, r'cbz\s+w8, 0x230440')
    at(hdd, 0x230434, r'R_AARCH64_CALL26\s+cds_is_sub_20_mhz_enabled')
    at(hdd, 0x230438, r'tst\s+w0, #0x1')
    at(hdd, 0x23043c, r'cinc\s+w20, w20, eq')
    update = bodies['hdd_update_nss_in_vdev']
    for band, source, initial, later in [('wzr', 0x230464, 0x230470, 0x20a4ac), ('#0x1', 0x230478, 0x230480, 0x20a4d4)]:
        at(hdd, source, r'mov\s+w1, w20')
        at(hdd, source + 4, rf'mov\s+w2, {band}')
        at(hdd, initial, r'R_AARCH64_CALL26\s+sme_update_vdev_type_nss')
        at(update, later - 8, r'mov\s+w1, #0x2')
        at(update, later - 4, rf'mov\s+w2, {band}')
        at(update, later, r'R_AARCH64_CALL26\s+sme_update_vdev_type_nss')
    sme = bodies['sme_update_vdev_type_nss']
    at(sme, 0x352570, r'mov\s+w10, #0x5508')
    at(sme, 0x352574, r'add\s+x10, x0, x10')
    at(sme, 0x352578, r'and\s+w11, w1, #0xff')
    at(sme, 0x35257c, r'cmp\s+w2, #0x1')
    at(sme, 0x352580, r'add\s+x12, x10, #0xa')
    at(sme, 0x352584, r'add\s+x9, x8, w2, uxtw #2')
    at(sme, 0x352588, r'csel\s+x10, x12, x10, eq')
    at(sme, 0x3525a0, r'ldr\s+w8, \[x9, #0xd74\]')
    at(sme, 0x3525a8, r'and\s+w8, w8, #0x7')
    at(sme, 0x3525ac, r'cmp\s+w8, w11')
    at(sme, 0x3525b0, r'csel\s+w5, w8, w11, lo')
    at(sme, 0x3525b4, r'strb\s+w5, \[x10\]')
    csr = bodies['csr_get_vdev_type_nss']
    at(csr, 0x364854, r'mov\s+x20, x1')
    at(csr, 0x364868, r'mov\s+x21, x2')
    at(csr, 0x364880, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x1b4155')
    at(csr, 0x364888, r'mov\s+w8, #0x5508')
    at(csr, 0x364890, r'adr\s+x11, 0x3648a0')
    at(csr, 0x364894, r'ldrb\s+w12, \[x10, x9\]')
    at(csr, 0x364898, r'add\s+x11, x11, x12, lsl #2')
    at(csr, 0x36489c, r'br\s+x11')
    require(rodata[0x1b4155] == 0, 'review STA mode jump')
    at(csr, 0x3648a0, r'ldrb\s+w9, \[x8\]')
    at(csr, 0x3648a4, r'strb\s+w9, \[x20\]')
    at(csr, 0x3648a8, r'ldrb\s+w6, \[x8, #0xa\]')
    at(csr, 0x364980, r'strb\s+w6, \[x21\]')
    create = bodies['vdevmgr_mlme_ext_hdl_create']
    at(create, 0x1a1124, r'add\s+x1, x19, #0x18')
    at(create, 0x1a1128, r'add\s+x2, x19, #0x19')
    at(bodies['vdev_mgr_create_send'], 0xdc080, r'ldrh\s+w11, \[x19, #0x18\]')
    at(bodies['vdev_mgr_create_send'], 0xdc094, r'strh\s+w11, \[sp, #0x14\]')
    encode = bodies['send_vdev_create_cmd_tlv']
    at(encode, 0x12fb7c, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x159947')
    require(b'nss_2g %d, nss_5g %d' in rodata[0x159947:0x159987].split(b'\0', 1)[0], 'check NSS order')
    for load, store, src, dst in [(0x12fbb0, 0x12fbc4, 12, 60), (0x12fbc8, 0x12fbd4, 12, 64),
                                  (0x12fbd8, 0x12fbdc, 13, 76), (0x12fbe0, 0x12fbe8, 13, 80)]:
        at(encode, load, rf'ldrb\s+w8, \[x22, #{src:#x}\]')
        at(encode, store, rf'str\s+w8, \[x25, #{dst:#x}\]')
    print('STA CREATE: min(per-band RX NSS, HDD cap), same TX/RX within each band. Runtime limits unknown.')


def check_pre_start(bodies, relocs):
    # The channel-switch path and add-BSS path share a preparation routine, but differ in peer setup.
    switch = bodies['lim_send_switch_chnl_params']
    at(switch, 0x2c71d4, r'R_AARCH64_CALL26\s+wma_pre_chan_switch_setup')
    at(switch, 0x2c71dc, r'cbnz\s+w0, 0x2c71fc')
    at(switch, 0x2c71f0, r'R_AARCH64_CALL26\s+vdev_mgr_start_send')
    at(bodies['wma_pre_chan_switch_setup'], 0x3a95b0, r'R_AARCH64_CALL26\s+wma_vdev_pre_start')
    add = bodies['lim_mlm_add_bss']
    at(add, 0x2a3144, r'R_AARCH64_CALL26\s+wma_pre_vdev_start_setup')
    at(add, 0x2a3178, r'R_AARCH64_CALL26\s+wma_vdev_pre_start')
    at(add, 0x2a3188, r'R_AARCH64_CALL26\s+vdev_mgr_start_send')
    pre = bodies['wma_vdev_pre_start']
    at(bodies['hdd_store_nss_chains_cfg_in_vdev'], 0x2385cc, r'R_AARCH64_CALL26\s+sme_populate_nss_chain_params')
    at(bodies['hdd_store_nss_chains_cfg_in_vdev'], 0x2385d8, r'R_AARCH64_CALL26\s+sme_store_nss_chains_cfg_in_vdev')
    at(bodies['sme_store_nss_chains_cfg_in_vdev'], 0x3456c0, r'R_AARCH64_CALL26\s+mlme_get_ini_vdev_config')
    at(bodies['mlme_get_ini_vdev_config'], 0x1985a0, r'add\s+x0, x0, #0x40')
    at(pre, 0x384e98, r'R_AARCH64_CALL26\s+mlme_get_ini_vdev_config')
    at(pre, 0x384ec0, r'str\s+x0, \[sp, #0x8\]')
    at(pre, 0x3850a4, r'ldr\s+x1, \[sp, #0x8\]')
    at(pre, 0x385094, r'mov\s+w8, #0x103f')
    at(pre, 0x38509c, r'cbz\s+w8, 0x3850ac')
    at(pre, 0x3850a8, r'R_AARCH64_CALL26\s+wma_vdev_nss_chain_params_send')
    at(pre, 0x385158, r'mov\s+w3, wzr')
    at(pre, 0x38515c, r'ldr\s+w1, \[x23, #0xb3c\]')
    at(pre, 0x385160, r'ldr\s+w2, \[x23, #0xb50\]')
    at(pre, 0x385164, r'R_AARCH64_CALL26\s+wma_set_tx_rx_aggr_size')
    at(pre, 0x385194, r'cbz\s+w8, 0x3851f0')
    at(pre, 0x3851a0, r'R_AARCH64_CALL26\s+wlan_mlme_get_max_amsdu_num')
    at(bodies['wlan_mlme_get_max_amsdu_num'], 0x1a45c8, r'ldrb\s+w8, \[x0, #0x51e\]')
    at(pre, 0x3851c0, r'mov\s+w3, #0x1')
    at(pre, 0x3851c8, r'R_AARCH64_CALL26\s+wma_set_tx_rx_aggr_size')
    at(pre, 0x3851f8, r'b.ne\s+0x385234')
    at(pre, 0x38520c, r'R_AARCH64_CALL26\s+wma_set_tx_rx_aggr_size_per_ac')
    at(bodies['wmi_unified_vdev_nss_chain_params_send'], 0x11f244, r'ldr\s+x8, \[x8, #0x98\]')
    require(re.search(r'(?m)^0*d9e0\s+R_AARCH64_ABS64\s+\.text\+0x12fd6c$', relocs), 'check tlv_ops + 0x98')
    chain = bodies['send_vdev_nss_chain_params_cmd_tlv']
    at(chain, 0x12fda8, r'mov\s+w9, #0x48')
    at(chain, 0x12fdb0, r'movk\s+w9, #0x2fb, lsl #16')
    at(chain, 0x12fe60, r'mov\s+w2, #0x4c')
    at(chain, 0x12fe64, r'mov\s+w3, #0x5021')
    aggr = bodies['wma_set_tx_rx_aggr_size']
    at(aggr, 0x391238, r'mov\s+w20, w1')
    at(aggr, 0x391250, r'mov\s+w19, w2')
    at(aggr, 0x391318, r'cmp\s+w20, #0x41')
    at(aggr, 0x39131c, r'b.lo\s+0x391330')
    at(aggr, 0x391320, r'cmp\s+w20, #0x200')
    at(aggr, 0x391324, r'b.eq\s+0x391330')
    at(aggr, 0x391328, r'cmp\s+w20, #0x400')
    at(aggr, 0x39132c, r'b.ne\s+0x3913c8')
    at(aggr, 0x39133c, r'str\s+w19, \[x25, #0xc\]')
    at(aggr, 0x391340, r'stp\s+w6, w20, \[x25, #0x4\]')
    at(aggr, 0x3912f0, r'mov\s+w8, #0x10')
    at(aggr, 0x3912f4, r'mov\s+w1, #0xf6')
    at(aggr, 0x3912f8, r'movk\s+w8, #0x20e, lsl #16')
    at(aggr, 0x391310, r'orr\s+w8, w8, #0x40')
    at(aggr, 0x391348, r'orr\s+w7, w7, #0x4')
    at(aggr, 0x391380, r'mov\s+w2, #0x14')
    at(aggr, 0x391384, r'mov\s+w3, #0x5019')
    print('Conditional WMI pre-start paths: NSS/chain 0x5021 TLV 76 B, aggregation 0x5019 TLV 20 B')


def check_htt_responses(rodata, bodies):
    handler = bodies['dp_htt_t2h_msg_handler']
    at(handler, 0x6d48, r'and\s+w9, w8, #0xff')
    at(handler, 0x6d58, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x17939c')
    at(handler, 0x6d60, r'adr\s+x11, 0x6cfc')
    at(handler, 0x6d64, r'ldrh\s+w12, \[x10, x9, lsl #1\]')
    at(handler, 0x6d68, r'add\s+x11, x11, x12, lsl #2')
    for kind, expected in [(0, 0x6d70), (0x30, 0x706c)]:
        offset = struct.unpack_from('<H', rodata, 0x17939c + 2 * kind)[0]
        require(0x6cfc + offset * 4 == expected, f'check HTT dispatch {kind:#x}')
    at(handler, 0x6d88, r'b\s+0x7124')
    at(handler, 0x7140, r'ubfx\s+w3, w8, #16, #8')
    at(handler, 0x7154, r'ubfx\s+w4, w9, #8, #8')
    at(handler, 0x7164, r'cmp\s+w8, #0x3')
    at(handler, 0x7184, r'cmp\s+w8, #0x86')
    at(handler, 0x718c, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x14c650')
    require(b'though compatible' in rodata[0x14c650:0x14c6a0].split(b'\0', 1)[0], 'check minor warning')
    at(handler, 0x7074, r'R_AARCH64_CALL26\s+\.text\+0x88e8')
    fmt = bodies['dp_htt_ppdu_id_fmt_handler']
    at(fmt, 0x88fc, r'ldr\s+w22, \[x1, #0x8\]')
    at(fmt, 0x8904, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x11e6f2')
    require(b'link_id: valid %u bits %u offset %u' in rodata[0x11e6f2:0x11e71a], 'check PPDU field order')
    at(fmt, 0x8914, r'ubfx\s+w20, w22, #17, #5')
    at(fmt, 0x8918, r'ubfx\s+w21, w22, #22, #5')
    at(fmt, 0x8934, r'tbz\s+w22, #0x10, 0x8948')
    at(fmt, 0x8940, r'strb\s+w21, \[x8\]')
    at(fmt, 0x8944, r'strb\s+w20, \[x8, #0x1\]')
    print('HTT type 0: host compares 3.134. Type 0x30: PPDU link ID format in W2, valid bit 16.')


def check_srng_params(symbols, data, rodata, bodies):
    soc = bodies['dp_soc_attach_wifi3']
    at(soc, 0x15ab0, r'mov\s+w8, #0x44e8')
    at(soc, 0x15ab4, r'add\s+x0, x19, x8')
    at(soc, 0x15ab8, r'R_AARCH64_CALL26\s+wlan_set_srng_cfg')
    cfg = bodies['wlan_set_srng_cfg']
    at(cfg, 0x3d943c, r'R_AARCH64_ADR_PREL_PG_HI21\s+g_wlan_srng_cfg')
    at(cfg, 0x3d95a4, r'str\s+x8, \[x0\]')
    at(cfg, 0x3d94c4, r'R_AARCH64_ADR_PREL_PG_HI21\s+wlan_srng_rxdma_buf_cfg')
    at(cfg, 0x3d946c, r'R_AARCH64_ADR_PREL_PG_HI21\s+wlan_srng_default_cfg')
    at(cfg, 0x3d9508, r'str\s+x11, \[x8, #0xa8\]')
    at(cfg, 0x3d94f0, r'str\s+w12, \[x8, #0xb0\]')
    at(cfg, 0x3d9520, r'stur\s+x10, \[x8, #0xb4\]')
    at(cfg, 0x3d9510, r'str\s+w12, \[x8, #0xbc\]')
    threshold = bodies['dp_srng_configure_interrupt_thresholds']
    at(threshold, 0xc78c, r'mov\s+w8, #0xc')
    at(threshold, 0xc790, r'ldr\s+x10, \[x0, #0x44e8\]')
    at(threshold, 0xc794, r'smull\s+x9, w2, w8')
    for insn, reg, field in [(0xc79c, 9, 0x24), (0xc7b4, 8, 0x28), (0xc7c4, 8, 0x2c), (0xc7d4, 8, 0x30)]:
        at(threshold, insn, rf'str\s+w{reg}, \[x1, #{field:#x}\]')
    at(threshold, 0xc7d0, r'orr\s+w8, w8, #0x10000')
    setup = bodies['hal_srng_setup_idx']
    at(setup, 0x3d6870, r'ldrh\s+w10, \[x8, #0x6\]')
    at(setup, 0x3d6874, r'str\s+w10, \[x11, #0x5c\]!')
    at(setup, 0x3d688c, r'str\s+w10, \[x27, #0x54\]!')
    at(setup, 0x3d68bc, r'str\s+w9, \[x27, #0xc\]')
    at(setup, 0x3d68c4, r'str\s+w9, \[x27, #0x10\]')
    at(setup, 0x3d6ab0, r'ldr\s+w9, \[x21, #0x2c\]')
    at(setup, 0x3d6ab4, r'mul\s+w9, w9, w10')
    at(setup, 0x3d6ab8, r'str\s+w9, \[x8, #0xd8\]')
    params = bodies['hal_get_srng_params']
    for read, field, out in [(0x3d71c8, 0x30, 0x24), (0x3d71d0, 0x34, 0x28),
                             (0x3d71d8, 0xa8, 0x2c), (0x3d71e0, 0x5c, 0x30)]:
        at(params, read, rf'ldr\s+w8, \[x1, #{field:#x}\]')
        at(params, read + 4, rf'str\s+w8, \[x2, #{out:#x}\]')
    ring = bodies['htt_srng_setup']
    at(ring, 0x47ec, r'add\s+x2, sp, #0x18')
    at(ring, 0x49c8, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x1071ad')
    require(b'hp_addr 0x%llx tp_addr 0x%llx' in rodata[0x1071ad:0x107200], 'check pointer order')
    at(ring, 0x49e8, r'stp\s+x27, x7, \[sp\]')
    at(ring, 0x4a84, r'mov\s+x22, x27')
    at(ring, 0x4bc8, r'ldr\s+x12, \[sp, #0x8\]')
    at(ring, 0x4bf8, r'stp\s+w10, w22, \[x25, #0x14\]')
    at(ring, 0x4c0c, r'stp\s+w8, w12, \[x25, #0xc\]')
    for read, mask in [(0x4bc0, 0x8000000), (0x4be0, 0x20000000), (0x4bf4, 0x10000000)]:
        at(ring, read, r'ldr\s+w9, \[sp, #0x48\]')
        at(ring, read + (8 if read == 0x4be0 else 16), rf'and\s+w9, w9, #{mask:#x}')
    at(ring, 0x4c28, r'ldr\s+w8, \[sp, #0x40\]')
    at(ring, 0x4c48, r'ldr\s+w9, \[sp, #0x3c\]')
    at(ring, 0x4c58, r'orr\s+w8, w8, w9, lsl #16')
    at(ring, 0x4c60, r'ldrb\s+w8, \[sp, #0x4a\]')
    at(ring, 0x4c68, r'ldr\s+w8, \[sp, #0x44\]')
    for kind, name, pos, expected in [(14, 'wlan_srng_rxdma_buf_cfg', 0x10090, (512, 0, 512)),
                                       (15, 'wlan_srng_default_cfg', 0x100c0, (8, 1, 0))]:
        require(re.search(rf'(?m)^0*{pos:x}\s+[^\n]*\.data\s+0*c\s+{name}$', symbols), f'check {name}')
        timer, batch, low = struct.unpack_from('<III', data, pos)
        require((timer, batch, low) == expected, f'check {name} defaults')
        row = 0x10df0 + 36 * kind
        words = struct.unpack_from('<H', data, row + 6)[0]
        direction = struct.unpack_from('<I', data, row + 0x18)[0]
        require((words, direction) == ((2, 0) if kind == 14 else (8, 1)), 'review RX SRNG geometry')
        w11 = (timer >> 3) << 16 | batch * words
        w12 = low * words if low and direction == 0 else 0
        require((w11, w12) == ((0x00400000, 0x400) if kind == 14 else (0x00010008, 0)),
                f'check HAL {kind} timer and threshold conversion')
        print(f'HAL {kind} compiled thresholds only: W11={w11:08x}, W12={w12:08x}')


def check_lengths(bodies):
    alloc = bodies['__qdf_nbuf_alloc']
    at(alloc, 0x81120, r'R_AARCH64_CALL26\s+__alloc_skb')
    at(alloc, 0x81124, r'mov\s+x19, x0')
    for i in range(3):
        at(alloc, 0x81134 + 4 * i, rf'stp\s+xzr, xzr, \[x19, #0x{0x48 - i * 16:x}\]')
    at(alloc, 0x8117c, r'str\s+x8, \[x19, #0xe0\]')
    ring = bodies['htt_srng_setup']
    at(ring, 0x4b0c, r'cmp\s+w27, #0x400')
    at(ring, 0x4b40, r'cmp\s+w9, #0x10, lsl #12')
    at(ring, 0x4c2c, r'mul\s+w8, w8, w26')
    at(ring, 0x4c54, r'lsr\s+w9, w9, #3')
    at(ring, 0x4c5c, r'stp\s+w8, wzr, \[x25, #0x2c\]')
    at(ring, 0x4c64, r'tbz\s+w8, #0x0, 0x4c80')
    at(ring, 0x4c7c, r'str\s+w8, \[x25, #0x30\]')
    print('SRNG W12 initialized, W13 unresolved. QDF control area clearing does not prove payload initialization.')
    send = bodies['htc_send_pkt']
    at(send, 0x6edf8, r'mov\s+x20, x1')
    at(send, 0x6eee0, r'mov\s+w1, #0x8')
    at(send, 0x6eee4, r'R_AARCH64_CALL26\s+skb_push')
    at(send, 0x6ef10, r'ldr\s+w8, \[x20, #0x2c\]')
    at(send, 0x6ef18, r'ldrb\s+w9, \[x20, #0x30\]')
    at(send, 0x6ef1c, r'orr\s+w8, w9, w8, lsl #16')
    at(send, 0x6ef20, r'str\s+w8, \[x25\]')
    at(send, 0x6efc4, r'R_AARCH64_CALL26\s+\.text\+0x6fb58')
    submit = bodies['htc_try_send']
    at(submit, 0x70d2c, r'ldr\s+w8, \[x25, #0x2c\]')
    at(submit, 0x70d40, r'add\s+w3, w8, #0x8')
    at(submit, 0x70d48, r'R_AARCH64_CALL26\s+hif_send_head')
    hif = bodies['hif_send_head']
    at(hif, 0x5b15c, r'mov\s+w25, w3')
    at(hif, 0x5b2e0, r'csel\s+w25, w25, w10, lt')
    at(hif, 0x5b2fc, r'mov\s+w2, w25')
    at(hif, 0x5b310, r'R_AARCH64_CALL26\s+ce_sendlist_buf_add')
    at(hif, 0x5b45c, r'R_AARCH64_CALL26\s+ce_sendlist_send')
    at(bodies['htt_soc_attach_target'], 0x66f8, r'str\s+wzr, \[x21\]')
    at(bodies['htt_srng_setup'], 0x4af4, r'lsr\s+w26, w27, #2')
    at(bodies['htt_srng_setup'], 0x4b30, r'orr\s+w8, w8, w26, lsl #16')
    at(bodies['htt_srng_setup'], 0x4b3c, r'mul\s+w9, w9, w26')
    at(bodies['htt_h2t_rx_ring_cfg'], 0x5dac, r'str\s+wzr, \[x24, #0x50\]!')
    hw = (WIFI / 'WifiHw.h').read_text()
    require('kHtcHeaderBytes = 8;' in hw and 'return payload + kHtcHeaderBytes;' in (WIFI / 'WifiHtc.h').read_text(),
            'review port HTC framing')
    print('Static lengths (bytes), linear unbundled path only, no packet capture')
    for fn, put, push, zero, load, source, symbol in [
        ('htt_soc_attach_target', 0x66dc, 0x66f0, 0x6728, 0x6740, 'WifiHtt.h', None),
        ('htt_srng_setup', 0x4a34, 0x4a48, 0x4cb0, 0x4cf0, 'WifiHtt.h', 'kHttSrngSetupWords'),
        ('htt_h2t_rx_ring_cfg', 0x5144, 0x515c, 0x5e50, 0x5e84, 'WifiDp.h', 'kHttRxSelectionWords'),
    ]:
        body = bodies[fn]
        stock = int(at(body, put - 4, r'mov\s+w1, #(0x[0-9a-f]+)')[1], 16)
        at(body, put, r'R_AARCH64_CALL26\s+skb_put')
        at(body, put + 12, r'mov\s+w1, wzr')
        at(body, push, r'R_AARCH64_CALL26\s+skb_push')
        at(body, zero - 4, rf'tbnz\s+w8, #0x2, 0x{load - 4:x}')
        at(body, zero, r'mov\s+w8, wzr')
        at(body, zero + 4, rf'b\s+0x{load:x}')
        at(body, load, r'ldr\s+w9, \[x20, #0x70\]')
        base = at(body, load + 4, r'add\s+x1, (x\d+), #0x10')[1]
        at(body, load + 8, r'add\s+w8, w9, w8')
        at(body, load + 16, rf'str\s+w8, \[{base}, #0x3c\]')
        at(body, load + 48, r'R_AARCH64_CALL26\s+htc_send_pkt')
        code = (WIFI / source).read_text()
        if symbol:
            decl = re.search(rf'\b{symbol}\s*=\s*(\d+);', hw)
            require(decl and f'bytes = {symbol} * 4' in code, f'review {symbol}')
            size = int(decl[1]) * 4
        else:
            version = re.search(r'inline uint32_t httBuildVersionReq\([^}]+?\n  return (\d+);\n}', code)
            require(version, 'review HTT version request')
            require('if (!requestTclV2) return 4;' in code and stock == 4 and int(version[1]) == 8,
                    'review Kiwi vs TCL version request lengths')
            print('Level 8 with TCL metadata v2: HTT/CE=8/16')
            size = 4
        if fn == 'htt_h2t_rx_ring_cfg':
            kiwi = int(re.search(r'\bkHttRxSelectionKiwiWords\s*=\s*(\d+);', hw)[1]) * 4
            require('bytes = kHttRxSelectionKiwiWords * 4' in code, 'review Kiwi selection size')
            print(f'{fn}: stock HTT/HIF={stock}/{stock+8}, Port72 HTT/CE={size}/{size+8}, Kiwi HTT/CE={kiwi}/{kiwi+8}')
        else:
            print(f'{fn}: stock HTT/HIF={stock}/{stock + 8}, port HTT/CE={size}/{size + 8}')


def check_kiwi_reo_and_repost(rodata, bodies):
    # PCI 0x1107 maps to arch_id = 1 (CDP_ARCH_TYPE_BE) at soc+0x4648 and link desc size 16384 at soc+0x464c.
    arch = bodies['cdp_get_arch_type_from_devid']
    at(arch, 0x3f18, r'mov\s+w9, #-0x1100')
    at(arch, 0x3f30, r'mov\s+w10, #0x3b')
    at(arch, 0x3f3c, r'mov\s+w10, #0x4680')
    at(arch, 0x3f44, r'b.ne\s+0x3f94')
    soc = bodies['dp_soc_attach_wifi3']
    at(soc, 0x15758, r'mov\s+w8, #-0x1100')
    at(soc, 0x15770, r'mov\s+w9, #0x3b')
    at(soc, 0x1577c, r'mov\s+w9, #0x4680')
    at(soc, 0x15788, r'mov\s+w21, #0x1')
    at(soc, 0x15a44, r'strh\s+w21, \[x25, #0x138\]')
    at(soc, 0x15a58, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x1dbeb8')
    require(struct.unpack_from('<I', rodata, 0x1dbeb8 + 4)[0] == 16384, 'check BE link desc count')

    # cfg+0x224 (nss_cfg) is forced to 0 -> always selects cfg+0x24 (dp_reo_dest_rings) and frag dst 0.
    cfg_attach = bodies['dp_soc_cfg_attach']
    at(cfg_attach, 0x3c7c98, r'mov\s+w1, wzr')
    at(cfg_attach, 0x3c7ca0, r'R_AARCH64_CALL26\s+wlan_cfg_set_dp_soc_nss_cfg')
    at(cfg_attach, 0x3c7ca8, r'ldr\s+w8, \[x0, #0x224\]')
    at(cfg_attach, 0x3c7cac, r'cbz\s+w8, 0x3c7cec')
    at(cfg_attach, 0x3c7d04, r'add\s+x8, x8, #0x24')
    at(cfg_attach, 0x3c7d10, r'strb\s+w8, \[x20\]')
    at(bodies['wlan_cfg_set_dp_soc_nss_cfg'], 0x3da9ac, r'str\s+w1, \[x0, #0x224\]')
    frag = bodies['dp_reo_frag_dst_set']
    at(frag, 0x3c3af4, r'ldrb\s+w8, \[x8, #0x224\]')
    at(frag, 0x3c3b00, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.rodata\+0x1d39e3')
    at(frag, 0x3c3b08, r'adr\s+x10, 0x3c3b18')
    at(frag, 0x3c3b24, r'strb\s+wzr, \[x1\]')
    require(0x3c3b18 + rodata[0x1d39e3] * 4 == 0x3c3b24, 'check dp_reo_frag_dst_set index 0 target')

    # Compiled defaults: dp_rx_hash=1 (0x160 -> cfg+0x20c), dp_reo_rings_map=0x7 (0x21c -> cfg+0x2c8).
    parse = bodies['cfg_parse']
    at(parse, 0xd28, r'mov\s+x12, #0x1')
    at(parse, 0xd2c, r'add\s+x11, x21, #0x15c')
    at(parse, 0xd30, r'movk\s+x12, #0x101, lsl #32')
    at(parse, 0xd44, r'str\s+x12, \[x11\]')
    at(parse, 0xe9c, r'mov\s+x12, #0x7')
    at(parse, 0xea0, r'add\s+x11, x21, #0x21c')
    at(parse, 0xed4, r'str\s+x12, \[x11\]')
    cfg_soc = bodies['wlan_cfg_soc_attach']
    at(cfg_soc, 0x3d9984, r'ldrb\s+w8, \[x0, #0x160\]')
    at(cfg_soc, 0x3d998c, r'strb\s+w8, \[x20, #0x20c\]')
    at(cfg_soc, 0x3d9c94, r'ldr\s+w8, \[x0, #0x21c\]')
    at(cfg_soc, 0x3d9c9c, r'str\s+w8, \[x20, #0x2c8\]')

    # REO ring layout & selector 7 proof: idx 3 (soc+0x1558, SRNG 4) is reserved for IPA (sel 4);
    # BE masks ~0x88 (excluding idx 3 and 7), so selector 7 maps to idx 4 = SRNG ID 5 (REO2SW5).
    at(bodies['dp_soc_srng_init'], 0x3c6c30, r'mov\s+w8, #0x1450')
    at(bodies['dp_ipa_ring_resource_setup'], 0x41f4ec, r'ldr\s+x24, \[x19, #0x1558\]')
    require(0x1450 + 3 * 0x58 == 0x1558, 'check IPA REO_DEST ring index 3 offset')
    ipa_auto = bodies['dp_ipa_enable_autonomy']
    at(ipa_auto, 0x41ff1c, r'mov\s+x9, #0x404040404040404')
    at(ipa_auto, 0x41ff3c, r'ldr\s+x8, \[x8, #0x50\]')
    at(bodies['hal_hw_txrx_default_ops_attach_be'], 0x3d35b4, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3d38d4')
    at(bodies['hal_hw_txrx_default_ops_attach_be'], 0x3d35c0, r'str\s+x10, \[x9, #0x50\]')
    at(bodies['hal_gen_reo_remap_val_generic_be'], 0x3d3918, r'orr\s+w0, w8, w9, lsl #28')
    ctx = bodies['dp_get_num_rx_contexts']
    at(ctx, 0x21658, r'mov\s+w8, #0x4648')
    at(ctx, 0x21664, r'ldr\s+w20, \[x9, #0x2c8\]')
    at(ctx, 0x21674, r'mov\s+w8, #-0x89')
    at(ctx, 0x21678, r'and\s+w20, w20, w8')

    # Target-attach REO programming sequence and Kiwi HAL register writes.
    attach = bodies['dp_soc_attach_target_wifi3']
    at(attach, 0x17144, r'ldrb\s+w8, \[x8, #0x20c\]')
    at(attach, 0x1714c, r'ldr\s+x8, \[x19, #0x570\]')
    at(attach, 0x17178, r'blr\s+x8')
    at(attach, 0x1721c, r'R_AARCH64_CALL26\s+dp_reo_frag_dst_set')
    at(attach, 0x17258, r'ldr\s+x8, \[x8, #0x20\]')
    at(attach, 0x17274, r'blr\s+x8')
    at(attach, 0x17280, r'ldr\s+x9, \[x8, #0x38\]')
    at(attach, 0x172a0, r'blr\s+x9')
    at(attach, 0x172b4, r'ldr\s+x8, \[x8, #0x40\]')
    at(attach, 0x172d4, r'blr\s+x8')
    at(bodies['hal_hw_txrx_default_ops_attach_be'], 0x3d3534, r'R_AARCH64_ADR_PREL_PG_HI21\s+hal_reo_setup_generic_be')
    at(bodies['hal_hw_txrx_default_ops_attach_be'], 0x3d3540, r'str\s+x10, \[x9, #0x20\]')
    kiwi = bodies['hal_kiwi_attach']
    at(kiwi, 0x3dcd70, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3de33c')
    at(kiwi, 0x3dcd7c, r'str\s+x9, \[x8, #0x38\]')
    at(kiwi, 0x3dcd80, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3de3f4')
    at(kiwi, 0x3dcd8c, r'str\s+x9, \[x8, #0x40\]')
    at(kiwi, 0x3dd1a0, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3e1bb0')
    at(kiwi, 0x3dd1ac, r'str\s+x9, \[x8, #0x300\]')
    setup = bodies['hal_reo_setup_generic_be']
    at(setup, 0x3d2348, r'ldr\s+x8, \[x8, #0x300\]')
    at(setup, 0x3d2368, r'mov\s+w2, #0x86a0')
    at(setup, 0x3d23b0, r'mov\s+w2, #0x9c40')
    at(setup, 0x3d23c0, r'mov\s+w1, #0x800c')
    at(setup, 0x3d240c, r'add\s+w20, w22, #0x4')
    reo_cfg = bodies['hal_reo_config_kiwi']
    at(reo_cfg, 0x3e1bcc, r'orr\s+w2, w1, #0xc')
    at(reo_cfg, 0x3e1bec, r'ldrb\s+w8, \[x19, #0x10\]')
    at(reo_cfg, 0x3e1c00, r'bfi\s+w2, w8, #17, #4')
    at(bodies['hal_reo_set_err_dst_remap_kiwi'], 0x3de350, r'mov\s+w1, #0x8028')
    at(bodies['hal_reo_set_err_dst_remap_kiwi'], 0x3de3a0, r'orr\s+w21, w21, #0x4')
    at(bodies['hal_reo_enable_pn_in_dest_kiwi'], 0x3de400, r'mov\s+w1, #0x804c')
    at(bodies['hal_reo_enable_pn_in_dest_kiwi'], 0x3de404, r'mov\s+w2, #0x1')

    # Stock RX cookie (11+9 bits, 0 generation bits) and in_use repost checks.
    va = bodies['dp_rx_desc_cookie_2_va_be']
    at(va, 0x3be6f4, r'ubfx\s+w8, w1, #9, #11')
    at(va, 0x3be708, r'ubfiz\s+x9, x1, #3, #9')
    proc = bodies['dp_rx_process_be']
    at(proc, 0x3bca60, r'ldrb\s+w8, \[x20, #0x1e\]')
    at(proc, 0x3bca64, r'tbnz\s+w8, #0x0, 0x3bcb78')
    at(proc, 0x3bca74, r'str\s+w8, \[x19, #0x3518\]')
    at(proc, 0x3bcac8, r'R_AARCH64_CALL26\s+dp_rx_dump_info_and_assert')
    reap = bodies['dp_rx_wbm_err_reap_desc_be']
    at(reap, 0x3bea44, r'lsr\s+x9, x8, #21')
    at(reap, 0x3bea48, r'lsr\s+x8, x8, #9')
    at(reap, 0x3bea4c, r'and\s+x8, x8, #0xff8')
    at(reap, 0x3bea74, r'ldrb\s+w8, \[x20, #0x1e\]')
    at(reap, 0x3bea78, r'tbz\s+w8, #0x0, 0x3beda4')
    at(reap, 0x3bedb0, r'str\s+w8, \[x27, #0x351c\]')
    at(reap, 0x3bedc4, r'R_AARCH64_CALL26\s+dp_rx_dump_info_and_assert')
    repl = bodies['__dp_rx_buffers_replenish']
    at(repl, 0x275fc, r'ldrb\s+w9, \[x8, #0x1e\]')
    at(repl, 0x27600, r'tbnz\s+w9, #0x0, 0x276c4')
    at(repl, 0x27604, r'orr\s+w9, w9, #0x1')
    at(repl, 0x2760c, r'strb\s+w9, \[x8, #0x1e\]')
    at(bodies['dp_rx_wbm_desc_nbuf_sanity_check'], 0x3cbf60, r'mov\s+w0, wzr')
    print('Kiwi REO & repost closure: arch_id=1, cfg+0x224=0, frag=0, IPA=REO2SW4(sel 4), '
          'sel 7=REO2SW5(SRNG 5), stock cookie has 0 gen bits (in_use check only).')


def check_kiwi_init_and_pdev_closure(bodies, symbols, code, relocs):
    funcs = sorted((int(addr, 16), int(size, 16), name) for addr, size, name in re.findall(
        r'(?m)^([0-9a-f]+)\s+\w+\s+F\s+\.text\s+([0-9a-f]+)\s+(\S+)$', symbols))

    def owner(addr):
        lo, hi = 0, len(funcs) - 1
        while lo <= hi:
            mid = (lo + hi) // 2
            s, sz, name = funcs[mid]
            if s <= addr < s + sz:
                return name
            if addr < s:
                hi = mid - 1
            else:
                lo = mid + 1
        return None

    tgt_prefixes = ('target_if', 'init_deinit', 'wma_', 'lmac_')
    str64_1678 = []
    str32_1e8 = []
    str32_140 = []
    add_16xx = []
    for off in range(0, len(code), 4):
        insn, = struct.unpack_from('<I', code, off)
        op = insn & 0xffc00000
        if op == 0xf9000000 and ((insn >> 10) & 0xfff) * 8 == 0x1678:
            str64_1678.append((off, owner(off)))
        elif op == 0xb9000000 and ((insn >> 10) & 0xfff) * 4 == 0x1e8:
            fn = owner(off)
            if fn and fn.startswith(tgt_prefixes):
                str32_1e8.append((off, fn))
        elif op == 0xb9000000 and ((insn >> 10) & 0xfff) * 4 == 0x140:
            fn = owner(off)
            if fn and fn.startswith(tgt_prefixes):
                str32_140.append((off, fn))
        if (insn & 0xff800000) == 0x91000000:
            imm = ((insn >> 10) & 0xfff) << (12 if ((insn >> 22) & 1) else 0)
            if imm in (0x1000, 0x1600, 0x1670, 0x1678, 0x1680):
                fn = owner(off)
                if fn and fn.startswith(tgt_prefixes):
                    add_16xx.append((off, fn, imm))

    # 1. target_info+0x1678 (tif_ops) is never written anywhere in target_if/init_deinit/wma/lmac -> always NULL.
    require(str64_1678 == [(0x2490, 'cfg_parse')], f'review new STR64 #0x1678: {str64_1678}')
    require(add_16xx == [(0x4dd350, 'wma_get_he_capabilities', 0x1000)], f'review new target_info ADD: {add_16xx}')
    at(bodies['wma_open'], 0x394d30, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x395a1c')
    at(bodies['wma_open'], 0x394d38, r'R_AARCH64_CALL26\s+target_if_register_legacy_service_ready_cb')
    at(bodies['target_if_register_legacy_service_ready_cb'], 0x91124, r'str\s+x19, \[x8, #0x18\]')
    legacy = bodies['wma_legacy_service_ready_event_handler']
    at(legacy, 0x395a4c, r'R_AARCH64_CALL26\s+wma_rx_ready_event')
    at(legacy, 0x395a68, r'R_AARCH64_CALL26\s+wma_rx_service_ready_ext2_event')
    at(legacy, 0x395a78, r'R_AARCH64_CALL26\s+wma_rx_service_ready_event')
    at(legacy, 0x395a88, r'R_AARCH64_CALL26\s+wma_rx_service_ready_ext_event')

    # 2. preferred_hw_mode (target_info+0x1e8) has only 3 stores (alloc=11, single-mode-1=12, rank writeback).
    require(str32_1e8 == [
        (0x91294, 'target_if_alloc_psoc_tgt_info'),
        (0x9674c, 'init_deinit_populate_hw_mode_capability'),
        (0x967f8, 'init_deinit_populate_hw_mode_capability'),
    ], f'review STR32 #0x1e8 in target/wma: {str32_1e8}')

    # 3. W54 (target_info+0x140 = resource+0x100) is written pre-INIT only by wma_rx_service_ready_event as 7.
    require(str32_140 == [
        (0x385044, 'wma_vdev_pre_start'),
        (0x398a28, 'wma_rx_service_ready_event'),
    ], f'review STR32 #0x140 in target/wma: {str32_140}')
    text_relocs = re.search(r'(?ms)^RELOCATION RECORDS FOR \[\.text\]:\s*(.*?)(?=^RELOCATION RECORDS FOR |\Z)', relocs)
    require(text_relocs, 'missing .text relocations')
    res_callers = [owner(int(a, 16)) for a in re.findall(
        r'(?m)^([0-9a-f]+)\s+R_AARCH64_(?:CALL26|JUMP26)\s+lmac_get_tgt_res_cfg$', text_relocs[1])]
    require(res_callers == ['wma_vdev_start_resp_handler', 'wma_add_peer', 'wma_pasn_peer_create'],
            f'review lmac_get_tgt_res_cfg callers: {res_callers}')
    require(not re.search(r'(?m)R_AARCH64_(?:CALL26|JUMP26)\s+lmac_get_preferred_hw_mode$', text_relocs[1]),
            'review lmac_get_preferred_hw_mode caller')

    # 4. SET_CURRENT_COUNTRY: reg_set_country writes 0xff -> reg_get_psoc_tx_ops+0x28 -> sole caller -> +0xe28 -> 0.
    cc_callers = [owner(int(a, 16)) for a in re.findall(
        r'(?m)^([0-9a-f]+)\s+R_AARCH64_(?:CALL26|JUMP26)\s+wmi_unified_set_country_cmd_send$', text_relocs[1])]
    require(cc_callers == ['tgt_if_regulatory_set_country_code'], f'review set_country callers: {cc_callers}')
    reg_cc = bodies['reg_set_country']
    at(reg_cc, 0xf94ac, r'mov\s+w8, #0xff')
    at(reg_cc, 0xf94b0, r'strb\s+w8, \[sp, #0x13\]')
    at(reg_cc, 0xf960c, r'R_AARCH64_CALL26\s+reg_get_psoc_tx_ops')
    at(reg_cc, 0xf9610, r'ldr\s+x8, \[x0, #0x28\]')
    at(reg_cc, 0xf9638, r'blr\s+x8')
    at(bodies['reg_get_psoc_tx_ops'], 0xedad4, r'add\s+x0, x8, #0x320')
    at(bodies['target_if_register_regulatory_tx_ops'], 0x9d698, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x9d7f0')
    at(bodies['target_if_register_regulatory_tx_ops'], 0x9d6a0, r'str\s+x9, \[x8, #0x348\]')
    at(bodies['tgt_if_regulatory_set_country_code'], 0x9d810, r'R_AARCH64_CALL26\s+wmi_unified_set_country_cmd_send')
    at(bodies['wmi_unified_set_country_cmd_send'], 0x123bf0, r'ldr\s+x8, \[x8, #0xdf8\]')
    at(bodies['send_set_country_cmd_tlv'], 0x1418b8, r'ldrb\s+w22, \[x1, #0x3\]')

    # 5. PDEV_SET_PARAM: WMA callers clear param+0x8 (is_host_pdev_id=0) -> +0xe00 legacy converter.
    at(bodies['wmi_unified_pdev_param_send'], 0x11f7f0, r'ldr\s+x8, \[x8, #0x120\]')
    for fn, clear_addr, clear_pat, call_addr in [
        ('wma_pre_vdev_start_setup', 0x386be4, r'str\s+wzr, \[sp, #0x10\]', 0x386bfc),
        ('wma_set_mgmt_frame_protection', 0x386d1c, r'str\s+wzr, \[sp, #0x10\]', 0x386d24),
        ('wma_set_cts2self_for_p2p_go', 0x3a4334, r'stp\s+w1, wzr, \[sp, #0xc\]', 0x3a4344),
        ('wma_set_idle_ps_config', 0x3a84b0, r'str\s+wzr, \[sp, #0x10\]', 0x3a84cc),
        ('wma_enable_disable_imps', 0x3a87c0, r'str\s+wzr, \[sp, #0x10\]', 0x3a87e0),
        ('wma_set_vc_mode_config', 0x3b055c, r'stp\s+w1, wzr, \[sp, #0xc\]', 0x3b056c),
    ]:
        at(bodies[fn], clear_addr, clear_pat)
        at(bodies[fn], call_addr, r'R_AARCH64_CALL26\s+wmi_unified_pdev_param_send')
    print('Kiwi INIT & PDEV closure: tif_ops(+0x1678)=NULL, preferred_hw_mode=11 on multi-mode EXT, '
          'W54=7 unconditional in wma_rx_service_ready_event, COUNTRY 0xff->+0xe28->0, WMA PDEV_SET_PARAM flag=0->+0xe00.')


def check_kiwi_runtime_mode(bodies, symbols, data):
    # The policy table stores a packed ID and a separate ordinal. Follow both until they diverge.
    def instructions(name, checks):
        for offset, instruction in checks.items():
            at(bodies[name], offset, re.escape(instruction).replace(r'\ ', r'\s+'))

    instructions('init_deinit_populate_hw_mode_capability', {0x96654: 'add x25, x19, #0x28', 0x966f4: 'mov x3, x25'})
    instructions('init_deinit_populate_mac_phy_capability', {
        0x964a4: 'add x8, x19, x8, lsl #8', 0x964ac: 'add x4, x8, #0x3e0'})
    instructions('extract_mac_phy_cap_service_ready_ext_tlv', {
        0x13ea14: 'mov x19, x4', 0x13eb18: 'ldr w9, [x21, #0x4]', 0x13eb20: 'str w9, [x19]'})
    # SME installs its host command callback only when firmware mode offload is disabled.
    at(bodies['sme_start'], 0x340688, r'R_AARCH64_ADR_PREL_PG_HI21\s+sme_pdev_set_hw_mode')
    instructions('sme_start', {0x3406a0: 'stp x10, x9, [sp, #0x10]'})
    instructions('policy_mgr_register_sme_cb', {
        0x17845c: 'tbnz w0, #0x0, 0x178468', 0x178460: 'ldr x8, [x19, #0x10]', 0x178464: 'str x8, [x20, #0x1a8]'})
    instructions('policy_mgr_is_hwmode_offload_enabled', {0x173f70: 'mov w1, #0x100'})
    instructions('wmi_tlv_attach', {
        0x147d3c: 'mov x9, #0x130', 0x147d44: 'movk x9, #0x12b, lsl #32', 0x147d60: 'str x9, [x8, #0x400]'})
    require(re.search(r'kWmiSvcHwModeOffload\s*=\s*304\b', (WIFI / 'WifiHw.h').read_text()), 'check offload bit 304')
    instructions('policy_mgr_update_hw_mode_list', {
        0x15e298: 'mov x23, x1', 0x15e4d4: 'add x19, x23, x20, lsl #8', 0x15e4dc: 'add x26, x19, #0x408',
        0x15e604: 'ldr w26, [x26]', 0x15e61c: 'lsl x8, x24, #3', 0x15e7ac: 'and x11, x26, #0x7',
        0x15e7c4: 'ldr x9, [x0, #0x4e8]', 0x15e7cc: 'orr x10, x10, x11', 0x15e7d0: 'str x10, [x9, x8]'})
    instructions('policy_mgr_get_matching_hw_mode_index', {
        0x153380: 'ldr x12, [x0, #0x4e8]', 0x153384: 'ldr x13, [x12, x5, lsl #3]',
        0x1533d4: 'add x5, x5, #0x1', 0x1533f4: 'and w19, w13, #0x7', 0x15343c: 'mov w0, w19'})
    instructions('policy_mgr_pdev_set_hw_mode', {
        0x14c2fc: 'mov w22, w0', 0x14c384: 'stp w22, wzr, [sp, #0x8]',
        0x14c390: 'ldr x8, [x21, #0x1a8]', 0x14c3c4: 'blr x8'})
    instructions('sme_pdev_set_hw_mode', {0x340a20: 'ldr w8, [x21]', 0x340a24: 'str w8, [x0, #0x20]'})
    instructions('csr_process_set_hw_mode', {0x366430: 'ldr w8, [x21, #0x20]', 0x366434: 'str w8, [x20, #0x8]'})
    instructions('lim_process_sme_req_messages', {
        0x2b2570: 'ldr w8, [x20, #0x8]', 0x2b2578: 'mov w9, #0x1169', 0x2b2588: 'str w8, [x0]'})
    instructions('wma_send_pdev_set_hw_mode_cmd', {0x39eaf0: 'ldr w1, [x21]'})
    instructions('wmi_unified_soc_set_hw_mode_cmd', {0x11f114: 'ldr x8, [x8, #0x130]'})
    instructions('send_pdev_set_hw_mode_cmd_tlv', {
        0x1316a8: 'mov w21, w1', 0x1316dc: 'mov w1, #0xff', 0x1316e8: 'ldr x8, [x8, #0xe00]',
        0x131708: 'stp w0, w21, [x22, #0x4]', 0x131754: 'mov w3, #0x401e'})
    instructions('send_pdev_set_dual_mac_config_cmd_tlv', {
        0x56c9f8: 'str w8, [x22, #0x8]', 0x56ca00: 'str w8, [x22, #0xc]', 0x56ca34: 'mov w3, #0x401f'})
    instructions('wma_start', {0x39737c: 'mov w1, #0xb0', 0x3973c8: 'mov w1, #0xb2'})
    instructions('wmi_tlv_attach', {0x147410: 'mov x6, #0x4010', 0x147440: 'str x6, [x8, #0x2c0]',
                                    0x1473f0: 'mov w4, #0x4012', 0x147404: 'str w4, [x8, #0x2c8]'})
    instructions('wma_pdev_set_hw_mode_resp_evt_handler', {
        0x397658: 'ldr w8, [x25, #0x8]', 0x397678: 'ldr w8, [x25, #0xc]', 0x397680: 'ldr w8, [x25, #0x10]',
        0x39772c: 'cbnz w8, 0x397758', 0x397750: 'ldr w1, [x25, #0xc]'})
    instructions('wma_pdev_set_dual_mode_config_resp_evt_handler', {
        0x397b64: 'ldr w8, [x21, #0x8]', 0x397b6c: 'cbnz w8, 0x397b80'})

    # wmitlv_get_attributes: low 24 bits ID, high byte descriptor count. Sizes include TLV headers.
    for name, expected in [('cmd_attr_list', {0x401e: [(0x203, 16)], 0x401f: [(0x204, 16)]}),
                           ('evt_attr_list', {0x4010: [(0x206, 20), (0x12, 12)], 0x4012: [(0x209, 12)]})]:
        sym = re.search(rf'(?m)^([0-9a-f]+)\s+[^\n]*\.data\s+([0-9a-f]+)\s+{name}$', symbols)
        require(sym, f'missing {name}')
        start, size = (int(v, 16) for v in sym.groups())
        require(size % 4 == 0 and start + size <= len(data), f'bad {name} range')
        words = struct.unpack_from(f'<{size // 4}I', data, start)
        pos, found = 0, {}
        while pos < len(words):
            opcode, count = words[pos] & 0xffffff, words[pos] >> 24
            pos += 1
            require(pos + count <= len(words), f'truncated {name}')
            if opcode in expected:
                require(opcode not in found, f'duplicate {name} entry')
                found[opcode] = [(v & 0xfff, (v >> 12) & 0x1ff) for v in words[pos:pos + count]]
            pos += count
        require(found == expected, f'recheck mode TLVs in {name}: {found}')
    print('Kiwi runtime: offload service 304 gates host callback. Matched MAC_PHY ID & 7 -> 0x401e (ID 5 gives 5), response 0x4010. '
          'Separate adapter policy 0x401f -> 0x4012. No unconditional READY sequence established.')


def check_kiwi_cookie_conversion(bodies):
    def instructions(name, checks):
        for offset, instruction in checks.items():
            at(bodies[name], offset, re.escape(instruction).replace(r'\ ', r'\s+'))

    # The SPT slot holds the descriptor's address, the cookie is (page << 9) | slot, and the slot wraps at 512.
    instructions('dp_rx_desc_pool_init_be', {
        0x3be4f8: 'str x25, [x9, w27, uxtw #3]', 0x3be50c: 'orr w9, w27, w9, lsl #9', 0x3be524: 'and w27, w9, #0x1ff'})
    # Each CMEM word holds the SPT page's address >> 12.
    instructions('dp_hw_cookie_conversion_init', {0x3b9238: 'lsr x2, x11, #12'})
    # Transmit completion: info0 bit 30 means words 0 and 1 are the SPT value, else the driver looks the cookie up itself.
    instructions('dp_tx_comp_get_params_from_hal_desc_be', {
        0x3bfd40: 'ldrb w8, [x1, #0xb]', 0x3bfd44: 'tbz w8, #0x6, 0x3bfd78', 0x3bfd48: 'ldr x8, [x1]'})
    # Receive release: info0 bit 16 likewise (word 0 | word 1 << 32), else the driver looks the cookie up in its own SPT copy.
    instructions('dp_rx_wbm_err_reap_desc_be', {
        0x3bea38: 'tbnz w8, #0x10, 0x3bea64', 0x3bea6c: 'orr x20, x8, x9, lsl #32'})
    # REO destination: the converted value (words 5 and 6) is read only when the push reason (word 7 bits 2:1) is nonzero.
    instructions('dp_rx_process_be', {
        0x3bc9ac: 'tst w8, #0x6', 0x3bc9b8: 'ldr w9, [x21, #0x14]', 0x3bc9bc: 'ldr w10, [x21, #0x18]',
        0x3bc9c0: 'orr x20, x9, x10, lsl #32'})
    header = (WIFI / 'WifiHw.h').read_text()
    for pattern in [r'kDpWbmRxCcDone\s*=\s*1u\s*<<\s*16\b', r'kDpWbmTxCcDone\s*=\s*1u\s*<<\s*30\b',
                    r'kDpReoPushMask\s*=\s*0x6u', r'kDpSptEntriesPerPage\s*=\s*kDpSptPageBytes\s*/\s*8']:
        require(re.search(pattern, header), f'check cookie conversion constant {pattern}')
    print('Cookie conversion: SPT slot and cookie layout, CMEM page words, converted TX/RX release and REO value flags verified')


def check_rx_hash_config(rodata, relocs, symbols, bodies):
    # check_kiwi_selection already follows dp_ol_if_ops to soc +8. The first
    # VDEV can request hash keys even when LRO itself stays disabled.
    section = re.search(r'(?ms)^RELOCATION RECORDS FOR \[\.rodata\]:\s*(.*?)(?=^RELOCATION RECORDS FOR |\Z)', relocs)
    require(section, 'missing .rodata relocations for rx_hash_config')
    for entry, name, pos, kind, bounds in [
        (0x16f068, 'dp_rx_hash', 0x160, 2, (0, 1)),
        (0x16f0e0, 'LROEnable', 0x163, 2, (0, 1)),
        (0x16f130, 'GROEnable', 0x168, 1, (0, 3)),
    ]:
        ref = re.search(rf'(?m)^0*{entry:x}\s+R_AARCH64_ABS64\s+\.rodata\+0x([0-9a-f]+)$', section[1])
        require(ref and rodata.startswith(name.encode() + b'\0', int(ref[1], 16)), f'check INI row {name}')
        require(struct.unpack_from('<II8xII', rodata, entry + 8) == (pos, kind, *bounds), f'check INI bounds {name}')
    init = bodies['cfg_parse']
    at(init, 0xd28, r'mov\s+x12, #0x1')
    at(init, 0xd2c, r'add\s+x11, x21, #0x15c')
    at(init, 0xd30, r'movk\s+x12, #0x101, lsl #32')
    at(init, 0xd44, r'str\s+x12, \[x11\]')  # +0x15c macid=1, +0x160 dp_rx_hash=1, +0x161 dp_rx_rr=1, +0x162 TSO=0, +0x163 LRO=0
    at(init, 0xebc, r'stp\s+xzr, x13, \[x21, #0x168\]')  # +0x168 GROEnable=0
    attach = bodies['wlan_cfg_soc_attach']
    at(attach, 0x3d9984, r'ldrb\s+w8, \[x0, #0x160\]')
    at(attach, 0x3d998c, r'strb\s+w8, \[x20, #0x20c\]')
    at(attach, 0x3d99a4, r'ldrb\s+w8, \[x0, #0x163\]')
    at(attach, 0x3d99ac, r'strb\s+w8, \[x20, #0x20e\]')
    at(attach, 0x3d99c4, r'ldr\s+w8, \[x0, #0x168\]')
    at(attach, 0x3d99c8, r'tbz\s+w8, #0x0, 0x3d99dc')
    at(attach, 0x3d99cc, r'strb\s+w22, \[x20, #0x210\]')
    at(bodies['wlan_cfg_is_rx_hash_enabled'], 0x3da968, r'ldrb\s+w0, \[x0, #0x20c\]')
    at(bodies['wlan_cfg_is_lro_enabled'], 0x3da944, r'ldrb\s+w0, \[x0, #0x20e\]')
    at(bodies['wlan_cfg_is_gro_enabled'], 0x3da938, r'ldrb\s+w0, \[x0, #0x210\]')
    v = bodies['dp_vdev_attach_wifi3']
    at(v, 0x179fc, r'add\s+x24, x8, #0x5c8')
    at(v, 0x17a00, r'ldrb\s+w8, \[x24\]')
    at(v, 0x17a04, r'cbz\s+w8, 0x17a20')
    for pc, off in [(0x17a3c, 0x20e), (0x17a44, 0x210), (0x17a4c, 0x20c)]:
        at(v, pc, rf'ldrb\s+w[89], \[x8, #{off:#x}\]')
    at(v, 0x17a50, r'cbz\s+w8, 0x17d34')
    at(v, 0x17a6c, r'ldrb\s+w9, \[x8, #0x20e\]')
    at(v, 0x17a74, r'ldrb\s+w8, \[x8, #0x210\]')
    at(v, 0x17a78, r'cbz\s+w8, 0x17a94')
    at(v, 0x17a7c, r'mov\s+w9, #0xee10')
    at(v, 0x17a84, r'movk\s+w9, #0x1, lsl #16')
    at(v, 0x17a8c, r'bfxil\s+w8, w9, #0, #18')
    at(v, 0x17a90, r'stp\s+w10, w8, \[sp, #0x30\]')
    ops = bodies['dp_initialize_arch_ops_be']
    at(ops, 0x3b97dc, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3bafa4')
    at(ops, 0x3b97ec, r'stp\s+x10, x13, \[x0, #0x198\]')
    at(v, 0x17a9c, r'ldr\s+x8, \[x19, #0x678\]')  # 0x4e0 + 0x198
    at(v, 0x17abc, r'blr\s+x8')
    key = bodies['dp_get_rx_hash_key_be']
    at(key, 0x3bafa4, 'paciasp')
    for pc, count in [(0x3bafbc, 20), (0x3bafc8, 44)]:
        at(key, pc, rf'mov\s+w1, #{count:#x}')
        at(key, pc + 4, r'R_AARCH64_CALL26\s+get_random_bytes')
    for base, name, offset, target in [(0xf0d8, 'dp_ol_if_ops', 0x48, 'target_if_lro_hash_config'),
                                       (0xd948, 'tlv_ops', 0x260, r'\.text\+0x135018')]:
        require(re.search(rf'(?m)^0*{base:x}\s+.*\.data\s+\w+\s+{name}$', symbols), name)
        require(re.search(rf'(?m)^0*{base + offset:x}\s+R_AARCH64_ABS64\s+{target}$', relocs), target)
    at(v, 0x17ac0, r'ldr\s+x8, \[x19, #0x8\]')
    at(v, 0x17ac4, r'ldr\s+x8, \[x8, #0x48\]')
    at(v, 0x17af4, r'blr\s+x8')
    at(v, 0x17af8, r'cbz\s+w0, 0x17c04')
    at(v, 0x17c8c, r'strb\s+w8, \[x24\]')
    at(bodies['target_if_lro_hash_config'], 0x92ec4, r'R_AARCH64_CALL26\s+wmi_unified_lro_config_cmd')
    at(bodies['wmi_unified_lro_config_cmd'], 0x120338, r'ldr\s+x8, \[x8, #0x260\]')
    cmd = bodies['send_lro_config_cmd_tlv']
    at(cmd, 0x135018, 'paciasp')
    at(cmd, 0x135058, r'mov\s+w8, #0x4c')
    at(cmd, 0x13505c, r'movk\s+w8, #0x1aa, lsl #16')
    at(cmd, 0x135124, r'ldr\s+x8, \[x8, #0xe00\]')
    at(cmd, 0x135140, r'blr\s+x8')
    at(cmd, 0x135154, r'str\s+w0, \[x23, #0x4c\]')
    at(cmd, 0x135188, r'mov\s+w3, #0xd010')
    at(cmd, 0x135194, r'mov\s+w2, #0x50')
    at(cmd, 0x135198, r'movk\s+w3, #0x1, lsl #16')
    at(cmd, 0x1351a4, r'R_AARCH64_CALL26\s+wmi_unified_cmd_send_fl')
    conv = bodies['wmi_tlv_pdev_id_conversion_enable']
    at(conv, 0x14334c, r'R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x141a1c')
    at(conv, 0x143358, r'str\s+x9, \[x8, #0xe00\]')
    print('Kiwi VDEV RX hash trigger verified: compiled dp_rx_hash=1/LRO=0/GRO=0, GRO/LRO sets 0x1/0x1ee10, '
          'once-guard pdev+0x155c8, WMI 0x1d010 TLV 0x1aa/80 B with converted pdev_id')


def check_ppdu_and_pdev_init(bodies):
    ppdu = bodies['dp_htt_ppdu_stats_attach']
    at(ppdu, 0x491f9c, r'mov\s+w0, #0x800')
    at(ppdu, 0x491fa4, r'str\s+x0, \[x19, #0x4170\]')
    dfs = bodies['send_dfs_phyerr_offload_en_cmd_tlv']
    at(dfs, 0x13fa80, r'mov\s+w8, #0x4')
    at(dfs, 0x13fa88, r'movk\s+w8, #0x250, lsl #16')
    at(dfs, 0x13fae8, r'mov\s+w2, #0x8')
    at(dfs, 0x13faec, r'mov\s+w3, #0xa005')
    at(dfs, 0x13faf4, r'R_AARCH64_CALL26\s+wmi_unified_cmd_send_fl')
    pdev = bodies['send_pdev_param_cmd_tlv']
    at(pdev, 0x13147c, r'mov\s+w8, #0xc')
    at(pdev, 0x131484, r'movk\s+w8, #0x52, lsl #16')
    at(pdev, 0x131520, r'mov\s+w2, #0x10')
    at(pdev, 0x131524, r'mov\s+w3, #0x4003')
    at(pdev, 0x13152c, r'R_AARCH64_CALL26\s+wmi_unified_cmd_send_fl')
    print('Kiwi PPDU/DFS/PDEV init verified: dp_htt_ppdu_stats_attach ring alloc 0x800 B, '
          'DFS phyerr offload WMI 0xa005 TLV 0x250/8 B, PDEV param WMI 0x4003 TLV 0x52/16 B')


def check_stock(tool, directory):
    disassemble(tool, directory / 'cnss2.ko', {
        'cnss_pci_dev_powerup': ['cnss_power_on_device', 'cnss_resume_pci_link', 'cnss_pci_start_mhi'],
        'cnss_wlan_enable': ['cnss_wlfw_wlan_cfg_send_sync', 'cnss_wlfw_wlan_mode_send_sync'],
        'cnss_wlfw_fw_ready_ind_cb': ['cnss_driver_event_post'],
        'cnss_wlan_disable': ['cnss_wlfw_wlan_mode_send_sync'],
    })
    module = directory / 'qca_cld3_kiwi_v2.ko'
    bodies = disassemble(tool, module, {
        'sme_start': ['policy_mgr_register_sme_cb'],
        'policy_mgr_register_sme_cb': ['policy_mgr_is_hwmode_offload_enabled'],
        'policy_mgr_is_hwmode_offload_enabled': ['wmi_service_enabled'],
        'policy_mgr_update_hw_mode_list': [],
        'policy_mgr_get_matching_hw_mode_index': [],
        'policy_mgr_get_hw_mode_idx_from_dbs_hw_list': ['policy_mgr_get_matching_hw_mode_index'],
        'policy_mgr_pdev_set_hw_mode': ['policy_mgr_get_hw_mode_idx_from_dbs_hw_list'],
        'sme_pdev_set_hw_mode': ['csr_queue_sme_command'],
        'csr_process_set_hw_mode': ['umac_send_mb_message_to_mac'],
        'lim_process_sme_req_messages': [],
        'wma_mc_process_handler': ['wma_send_pdev_set_hw_mode_cmd', 'wma_send_pdev_set_dual_mac_config'],
        'wma_send_pdev_set_hw_mode_cmd': ['wmi_unified_soc_set_hw_mode_cmd'],
        'wmi_unified_soc_set_hw_mode_cmd': [],
        'send_pdev_set_hw_mode_cmd_tlv': ['wmi_unified_cmd_send_fl'],
        'hdd_start_adapter': ['policy_mgr_find_if_fw_supports_dbs', 'policy_mgr_get_updated_scan_and_fw_mode_config',
                              'sme_soc_set_dual_mac_config'],
        'wma_send_pdev_set_dual_mac_config': ['wmi_unified_pdev_set_dual_mac_config_cmd'],
        'send_pdev_set_dual_mac_config_cmd_tlv': ['wmi_unified_cmd_send_fl'],
        'wma_start': [],
        'wma_pdev_set_hw_mode_resp_evt_handler': ['policy_mgr_update_hw_mode_index'],
        'wma_pdev_set_dual_mode_config_resp_evt_handler': ['policy_mgr_update_dbs_scan_config', 'policy_mgr_update_dbs_fw_config'],
        'dbglog_init': [],
        'is_diag_event_tlv': [],
        'diag_fw_handler': ['cds_get_radio_index', 'nl_srv_bcast'],
        'fw_diag_data_event_handler': ['.text+0x4097c8'],
        'wmi_rx_diag_event_work': ['__wmi_control_rx'],
        'lmac_get_tgt_res_cfg': [],
        'init_deinit_populate_service_bitmap': ['wmi_save_service_bitmap'],
        'wmi_save_service_bitmap': [],
        'save_service_bitmap_tlv': ['qdf_mem_copy'],
        'convert_host_pdev_id_to_target_pdev_id_legacy': [],
        'convert_host_pdev_id_to_target_pdev_id': [],
        'wmi_pdev_id_conversion_enable': [],
        'wmi_tlv_pdev_id_conversion_enable': [],
        'wma_open': ['wmi_unified_register_module', 'wmi_unified_attach', 'target_if_register_legacy_service_ready_cb', '.text+0x395ba0'],
        'target_if_register_legacy_service_ready_cb': [],
        'wma_legacy_service_ready_event_handler': ['wma_rx_ready_event', 'wma_rx_service_ready_event',
                                                   'wma_rx_service_ready_ext_event', 'wma_rx_service_ready_ext2_event'],
        'reg_set_country': ['reg_get_psoc_tx_ops'],
        'reg_get_psoc_tx_ops': [],
        'target_if_register_regulatory_tx_ops': [],
        'tgt_if_regulatory_set_country_code': ['wmi_unified_set_country_cmd_send'],
        'wmi_unified_set_country_cmd_send': [],
        'wmi_unified_pdev_param_send': [],
        'wma_set_mgmt_frame_protection': ['wmi_unified_pdev_param_send'],
        'wma_set_cts2self_for_p2p_go': ['wmi_unified_pdev_param_send'],
        'wma_set_idle_ps_config': ['wmi_unified_pdev_param_send'],
        'wma_enable_disable_imps': ['wmi_unified_pdev_param_send'],
        'wma_set_vc_mode_config': ['wmi_unified_pdev_param_send'],
        'cdp_get_arch_type_from_devid': [],
        'wlan_cfg_set_dp_soc_nss_cfg': [],
        'dp_reo_frag_dst_set': [],
        'dp_ipa_ring_resource_setup': ['hal_get_srng_params'],
        'dp_ipa_enable_autonomy': ['hal_reo_read_write_ctrl_ix'],
        'dp_get_num_rx_contexts': [],
        'hal_gen_reo_remap_val_generic_be': [],
        'hal_reo_setup_generic_be': [],
        'hal_reo_config_kiwi': [],
        'hal_reo_set_err_dst_remap_kiwi': [],
        'hal_reo_enable_pn_in_dest_kiwi': [],
        'dp_rx_desc_cookie_2_va_be': [],
        'dp_rx_desc_pool_init_be': [],
        'dp_hw_cookie_conversion_init': [],
        'dp_tx_comp_get_params_from_hal_desc_be': [],
        'dp_rx_process_be': ['dp_rx_dump_info_and_assert'],
        'dp_rx_wbm_err_reap_desc_be': ['dp_rx_dump_info_and_assert'],
        'dp_rx_wbm_desc_nbuf_sanity_check': [],
        'wma_set_default_tgt_config': ['qdf_mem_set'],
        'init_deinit_populate_target_cap': ['wmi_get_target_cap_from_service_ready'],
        'wmi_get_target_cap_from_service_ready': [],
        'extract_service_ready_tlv': [],
        'init_deinit_chainmask_config': [],
        'wmi_unified_attach': [],
        'wlan_objmgr_pdev_obj_create': ['wlan_objmgr_psoc_pdev_attach'],
        'wlan_objmgr_psoc_pdev_attach': [],
        'wlan_get_pdev_id_from_vdev_id': [],
        'vdev_mgr_create_send': ['tgt_vdev_mgr_create_send'],
        'tgt_vdev_mgr_create_send': [],
        'target_if_vdev_mgr_register_tx_ops': [],
        'target_if_vdev_mgr_create_send': ['wmi_unified_vdev_create_send'],
        'wmi_unified_vdev_create_send': [],
        'wma_update_channel_list': ['qdf_mem_set', 'wmi_unified_scan_chan_list_cmd_send'],
        'wmi_unified_scan_chan_list_cmd_send': [],
        'init_deinit_service_ready_event_handler': ['init_deinit_populate_service_bitmap', 'init_deinit_populate_target_cap',
                                                    'init_deinit_chainmask_config', 'wmi_service_enabled',
                                                    'init_deinit_prepare_send_init_cmd'],
        'init_deinit_service_ext_ready_event_handler': ['init_deinit_populate_hw_mode_capability', 'wmi_service_enabled',
                                                        'init_deinit_is_preferred_hw_mode_supported', 'init_deinit_prepare_send_init_cmd'],
        'init_deinit_is_preferred_hw_mode_supported': [],
        'init_deinit_populate_service_ready_ext2_param': ['wmi_extract_service_ready_ext2'],
        'wmi_extract_service_ready_ext2': [],
        'extract_service_ready_ext2_tlv': [],
        'init_deinit_service_ext2_ready_event_handler': ['init_deinit_populate_service_ready_ext2_param',
                                                         'init_deinit_populate_mac_phy_cap_ext2', 'init_deinit_prepare_send_init_cmd'],
        'init_deinit_prepare_send_init_cmd': ['init_deinit_is_service_ext_msg', 'init_deinit_derive_band_to_mac_param',
                                              'wmi_service_enabled', 'wmi_unified_init_cmd_send'],
        'target_if_alloc_psoc_tgt_info': ['__qdf_mem_malloc'],
        'init_deinit_is_service_ext_msg': ['wmi_service_enabled'],
        'hdd_update_tgt_cfg': ['.text+0x2303d4'],
        'hdd_update_vdev_nss': ['wlan_mlme_get_vht_enable2x2', 'cds_is_sub_20_mhz_enabled', 'sme_update_vdev_type_nss'],
        'hdd_update_nss_in_vdev': ['sme_update_nss_in_mlme_cfg', 'sme_update_vdev_type_nss'],
        'sme_update_vdev_type_nss': [],
        'csr_get_vdev_type_nss': [],
        'vdevmgr_mlme_ext_hdl_create': ['csr_get_vdev_type_nss', 'vdev_mgr_create_send'],
        'init_deinit_derive_band_to_mac_param': [],
        'wmi_unified_init_cmd_send': [],
        'wma_rx_service_ready_ext_event': ['.text+0x399ccc'],
        'wma_rx_service_ready_ext2_event': [],
        'convert_target_pdev_id_to_host_pdev_id_legacy': [],
        'init_deinit_populate_hw_mode_capability': ['init_deinit_populate_mac_phy_capability'],
        'init_deinit_populate_mac_phy_capability': ['wmi_extract_mac_phy_cap_service_ready_ext'],
        'wmi_extract_mac_phy_cap_service_ready_ext': [],
        'extract_mac_phy_cap_service_ready_ext_tlv': ['qdf_mem_copy'],
        'wma_populate_soc_caps': ['qdf_trace_msg'],
        'wma_get_rx_chainmask': [],
        'send_vdev_create_cmd_tlv': ['wmi_buf_alloc_fl', 'wmi_unified_cmd_send_fl'],
        'send_scan_chan_list_cmd_tlv': ['wmi_buf_alloc_fl', 'wmi_unified_cmd_send_fl'],
        'send_pdev_param_cmd_tlv': ['wmi_buf_alloc_fl', 'wmi_unified_cmd_send_fl'],
        'send_set_country_cmd_tlv': ['wmi_buf_alloc_fl', 'wmi_unified_cmd_send_fl'],
        'init_cmd_send_tlv': ['wmi_unified_cmd_send_fl'],
        'cfg_parse': ['.text+0x2e68'],
        'cfg_psoc_get_values': [],
        'mlme_cfg_on_psoc_enable': ['cfg_psoc_get_values'],
        'hdd_store_nss_chains_cfg_in_vdev': ['sme_populate_nss_chain_params', 'sme_store_nss_chains_cfg_in_vdev'],
        'sme_store_nss_chains_cfg_in_vdev': ['mlme_get_ini_vdev_config'],
        'sme_populate_nss_chain_params': ['wlan_coex_psoc_get_btc_chain_mode'],
        'mlme_get_ini_vdev_config': ['wlan_vdev_mlme_get_ext_hdl'],
        'wlan_mlme_get_max_amsdu_num': ['wlan_psoc_mlme_get_ext_hdl'],
        'cfg_ini_item_handler': [],
        'wlan_cfg_soc_attach': ['cfg_psoc_get_values'],
        'wlan_cfg_rx_buffer_size': [],
        'dp_rx_word_mask_subscribe_be': [],
        '__qdf_nbuf_alloc': ['__alloc_skb'],
        'cds_open': ['wlan_dp_txrx_soc_attach'],
        'wlan_dp_txrx_soc_attach': ['dp_soc_attach_wifi3'],
        'dp_soc_attach_wifi3': ['dp_configure_arch_ops', 'wlan_set_srng_cfg'],
        'dp_configure_arch_ops': ['dp_initialize_arch_ops_be'],
        'dp_initialize_arch_ops_be': [],
        'dp_vdev_attach_wifi3': [],
        'wlan_cfg_is_rx_hash_enabled': [],
        'wlan_cfg_is_lro_enabled': [],
        'wlan_cfg_is_gro_enabled': [],
        'dp_htt_ppdu_stats_attach': ['__qdf_mem_malloc'],
        'send_dfs_phyerr_offload_en_cmd_tlv': ['wmi_unified_cmd_send_fl'],
        'dp_get_rx_hash_key_be': ['get_random_bytes'],
        'target_if_lro_hash_config': ['qdf_mem_copy', 'wmi_unified_lro_config_cmd'],
        'wmi_unified_lro_config_cmd': [],
        'send_lro_config_cmd_tlv': ['wmi_unified_cmd_send_fl'],
        'dp_soc_attach_target_wifi3': ['htt_soc_attach_target', 'htt_srng_setup', 'dp_htt_setup_rxdma_err_dst_ring'],
        'dp_htt_setup_rxdma_err_dst_ring': ['htt_srng_setup'],
        'dp_rxdma_ring_sel_cfg_be': ['wlan_cfg_rx_buffer_size', 'htt_h2t_rx_ring_cfg'],
        'hal_kiwi_attach': ['hal_hw_txrx_default_ops_attach_be'],
        'hal_srng_setup_idx': [],
        'dp_soc_cfg_attach_be': ['dp_soc_cfg_attach'],
        'dp_soc_cfg_attach': ['wlan_cfg_set_dp_soc_nss_cfg', 'wlan_cfg_num_tcl_data_rings', 'wlan_cfg_num_nss_tcl_data_rings'],
        'dp_srng_init_be': ['dp_srng_init_idx'],
        'dp_srng_init_idx': ['hal_srng_setup_idx', 'dp_srng_configure_interrupt_thresholds'],
        'dp_srng_msi_setup': [],
        'dp_srng_configure_interrupt_thresholds': ['dp_srng_configure_nf_interrupt_thresholds'],
        'hal_attach': ['hal_kiwi_attach'],
        'dp_pdev_attach_wifi3': ['dp_srng_alloc'],
        'dp_mon_ops_register': ['dp_mon_ops_register_cmn_2_0', 'dp_mon_ops_register_tx_2_0'],
        'dp_mon_soc_attach': ['dp_context_alloc_mem', 'dp_mon_ops_register'],
        'dp_mon_register_feature_ops_1_0': [],
        'dp_rx_mon_hdr_length_set': [],
        'dp_mon_mac_filter_set': [],
        'dp_mon_htt_srng_setup_1_0': ['dp_mon_htt_dest_srng_setup', 'htt_srng_setup'],
        'dp_mon_htt_dest_srng_setup': ['htt_srng_setup'],
        'dp_mon_pdev_htt_srng_setup_2_0': ['dp_tx_mon_pdev_htt_srng_setup_2_0'],
        'dp_mon_rings_alloc_1_0': ['dp_srng_alloc', 'dp_mon_dest_rings_alloc'],
        'wlan_set_srng_cfg': [],
        'hal_get_srng_params': [],
        'dp_soc_srng_init': [],
        'hal_reo_ring_remap_value_get_be': [],
        'wma_rx_service_ready_event': ['wmi_service_enabled'],
        'wmi_service_enabled': [],
        'wmi_tlv_attach': [],
        'save_ext_service_bitmap_tlv': ['qdf_mem_copy'],
        'is_service_enabled_tlv': [],
        'dp_soc_attach_be': [],
        'dp_rx_pdev_desc_pool_init': ['wlan_cfg_rx_buffer_size', 'dp_rx_desc_pool_init'],
        '__dp_rx_buffers_replenish': ['dp_rx_buffer_pool_nbuf_alloc', 'dp_rx_buffer_pool_nbuf_map'],
        'hal_hw_txrx_default_ops_attach_be': [],
        'hal_rxdma_buff_addr_info_set_be': [],
        'hal_rx_ret_buf_manager_get_be': [],
        'dp_rx_desc_sanity': [],
        'dp_reo_remap_config_be': ['dp_reo_remap_config'],
        'dp_reo_remap_config': ['ipa_config_is_vlan_enabled'],
        'hal_compute_reo_remap_ix2_ix3_kiwi': [],
        'hal_rx_get_tlv_size_generic_be': [],
        'hal_rx_msdu_end_offset_get_generic': [],
        'hal_rx_mpdu_start_offset_get_generic': [],
        'hal_rx_en_mcast_fp_data_filter_kiwi': [],
        'dp_mon_register_feature_ops_2_0': [],
        'dp_rx_mon_enable_set': [],
        'dp_rx_mon_pkt_tlv_offset_subscribe': [],
        'dp_rx_mon_enable_mpdu_logging': [],
        'dp_rx_mon_enable_fpmo': [],
        'htt_soc_attach_target': ['skb_put', 'htc_send_pkt'],
        'dp_htt_t2h_msg_handler': ['htc_dec_return_htt_runtime_cnt', '.text+0x88e8'],
        'dp_htt_ppdu_id_fmt_handler': ['qdf_trace_msg'],
        'htt_srng_setup': ['hal_srng_get_entrysize', 'hal_get_srng_params', '__qdf_nbuf_alloc', 'skb_put', 'htc_send_pkt'],
        'htt_h2t_rx_ring_cfg': ['__qdf_nbuf_alloc', 'skb_put', 'htc_send_pkt'],
        'htc_send_pkt': ['skb_push', '.text+0x6fb58'],
        'htc_try_send': ['hif_send_head'],
        'hif_send_head': ['ce_sendlist_buf_add', 'ce_sendlist_send'],
        'sta_mlme_vdev_start_send': ['lim_sta_mlme_vdev_start_send'],
        'lim_sta_mlme_vdev_start_send': ['lim_process_mlm_join_req'],
        'lim_process_mlm_join_req': ['lim_send_switch_chnl_params'],
        'lim_send_switch_chnl_params': ['lim_pre_vdev_start', 'wma_pre_chan_switch_setup', 'vdev_mgr_start_send'],
        'wma_pre_chan_switch_setup': ['wma_get_channel_switch_in_progress', 'wma_remove_beacon_filter', 'wma_vdev_pre_start'],
        'wma_get_channel_switch_in_progress': ['mlme_is_chan_switch_in_progress'],
        'wma_sta_vdev_up_send': ['vdev_mgr_up_send', 'wma_add_beacon_filter'],
        'wma_add_beacon_filter': ['wmi_unified_cmd_send_fl'],
        'wma_remove_beacon_filter': ['wmi_unified_cmd_send_fl'],
        'wma_register_mgmt_frm_client': [],
        'wma_mgmt_rx_process': ['wmi_extract_mgmt_rx_params', 'reg_legacy_chan_to_freq', '.text+0x3a5b10'],
        'wmi_extract_mgmt_rx_params': [],
        'extract_mgmt_rx_params_tlv': [],
        'mgmt_txrx_rx_handler': [],
        'wlan_lmac_if_umac_rx_ops_register': [],
        'tgt_mgmt_txrx_rx_frame_handler': ['.text+0xaa63c'],
        'wlan_mgmt_rx_beacon_rate_limit': ['wlan_objmgr_get_pdev_by_id'],
        'pe_register_mgmt_rx_frm_callback': ['wlan_mgmt_txrx_register_rx_cb', 'wma_register_mgmt_frm_client'],
        'pe_handle_mgmt_frame': ['wma_form_rx_packet', '.text+0x284dc4', '.text+0x285138', 'sys_bbt_process_message_core'],
        'pe_filter_bcn_probe_frame': [],
        'lim_fill_pe_session': ['lim_set_bcn_probe_filter'],
        'lim_set_bcn_probe_filter': [],
        'pe_delete_session': ['lim_reset_bcn_probe_filter'],
        'lim_reset_bcn_probe_filter': ['qdf_mem_set'],
        'sys_bbt_process_message_core': ['lim_is_pkt_candidate_for_drop', 'scheduler_post_message_debug'],
        'lim_mlm_add_bss': ['wma_pre_vdev_start_setup', 'wma_vdev_pre_start', 'vdev_mgr_start_send'],
        'wma_vdev_nss_chain_params_send': ['wmi_unified_vdev_nss_chain_params_send'],
        'wmi_unified_vdev_nss_chain_params_send': [],
        'send_vdev_nss_chain_params_cmd_tlv': ['wmi_buf_alloc_fl', 'wmi_unified_cmd_send_fl'],
        'wma_set_tx_rx_aggr_size': ['wmi_service_enabled', 'wmi_unified_cmd_send_fl'],
        'vdev_mgr_start_send': ['tgt_vdev_mgr_start_send'],
        'target_if_vdev_mgr_start_send': ['wmi_unified_vdev_start_send'],
        'target_if_vdev_mgr_wmi_event_register': [],
        'wmi_vdev_attach_tlv': [],
        'wmi_extract_vdev_start_resp': [],
        'extract_vdev_start_resp_tlv': ['qdf_mem_set'],
        'target_if_vdev_mgr_start_response_handler': ['wmi_extract_vdev_start_resp', 'target_if_vdev_mgr_rsp_timer_stop'],
        'tgt_vdev_mgr_register_rx_ops': [],
        'tgt_vdev_mgr_start_response_handler': ['wlan_vdev_mlme_get_cmpt_obj'],
        'vdevmgr_vdev_start_rsp_handle': ['wma_vdev_start_resp_handler'],
        'wma_vdev_start_resp_handler': ['mlme_get_assoc_type', 'mlme_is_chan_switch_in_progress',
                                       'wma_handle_channel_switch_resp', '.text+0x380fb0'],
        'wma_handle_channel_switch_resp': ['lim_process_switch_channel_rsp', 'wlan_vdev_mlme_sm_deliver_evt'],
        'wma_vdev_start_rsp': ['wlan_vdev_mlme_sm_deliver_evt', 'lim_handle_add_bss_rsp'],
        'sta_mlme_start_continue': ['wma_sta_mlme_vdev_start_continue'],
        'wma_sta_mlme_vdev_start_continue': ['mlme_get_assoc_type', 'lim_process_switch_channel_rsp', 'lim_handle_add_bss_rsp'],
        'wma_vdev_pre_start': ['mlme_get_ini_vdev_config', 'wma_vdev_nss_chain_params_send',
                               'wlan_mlme_get_max_amsdu_num', 'wma_set_tx_rx_aggr_size', 'wma_set_tx_rx_aggr_size_per_ac'],
        'wma_pre_vdev_start_setup': ['wma_create_peer', 'wmi_unified_pdev_param_send'],
        'lim_process_beacon_frame': ['lim_check_and_announce_join_success'],
        'lim_process_probe_rsp_frame': ['lim_check_and_announce_join_success'],
        'lim_process_switch_channel_rsp': ['tx_timer_activate', 'lim_send_probe_req_mgmt_frame', 'lim_process_mlm_join_cnf'],
        'lim_process_join_failure_timeout': ['lim_deactivate_and_change_timer', 'lim_process_mlm_rsp_messages'],
        'lim_check_and_announce_join_success': ['lim_is_null_ssid', 'qdf_mem_cmp', 'lim_deactivate_and_change_timer',
                                                'lim_process_mlm_rsp_messages'],
        'lim_process_mlm_rsp_messages': ['lim_process_mlm_join_cnf'],
        'lim_process_mlm_join_cnf': ['lim_sta_send_add_bss_pre_assoc'],
        'lim_sta_send_add_bss_pre_assoc': ['wma_pre_assoc_req', 'lim_process_sta_add_bss_rsp_pre_assoc'],
        'lim_process_sta_add_bss_rsp_pre_assoc': ['lim_process_mlm_req_messages'],
        'lim_process_mlm_req_messages': ['lim_send_auth_mgmt_frame', 'lim_send_assoc_req_mgmt_frame'],
    })
    # The BE operation is indirect. Check both the installation and consumption of the slot.
    for fn, evidence in [
        ('dp_configure_arch_ops', r'3fcc:\s+add\s+x0, x19, #0x4e0'),
        ('dp_initialize_arch_ops_be', r'3b974c:\s+R_AARCH64_ADR_PREL_PG_HI21\s+\.text\+0x3ba564'),
        ('dp_initialize_arch_ops_be', r'3b975c:\s+stp\s+x12, x14, \[x0, #0x70\]'),
        ('dp_soc_attach_target_wifi3', r'17084:\s+ldr\s+x8, \[x19, #0x550\]'),
        ('dp_soc_attach_target_wifi3', r'170a4:\s+blr\s+x8'),
        ('dp_rxdma_ring_sel_cfg_be', r'3ba564:\s+paciasp'),
    ]:
        require(re.search(evidence, bodies[fn]), f'check BE callback evidence in {fn}')
    print('BE RX selection callback slot +0x4e0 +0x70 = +0x550 verified statically')
    rodata = section_bytes(tool, module, '.rodata')
    symbols = subprocess.check_output([tool, '-t', str(module)], text=True)
    data = section_bytes(tool, module, '.data')
    check_reo_table(symbols, data, bodies)
    check_htt_responses(rodata, bodies)
    check_srng_params(symbols, data, rodata, bodies)
    relocs = subprocess.check_output([tool, '-r', str(module)], text=True)
    check_rx_rings(rodata, bodies)
    threshold, size = check_config(rodata, relocs, bodies)
    check_kiwi_selection(relocs, bodies, threshold, size)
    check_kiwi_monitor_and_target_attach(symbols, data, rodata, relocs, bodies)
    check_kiwi_reo_and_repost(rodata, bodies)
    check_rx_hash_config(rodata, relocs, symbols, bodies)
    check_ppdu_and_pdev_init(bodies)
    check_rx_ownership(bodies)
    check_service_map(bodies)
    check_pre_start(bodies, relocs)
    check_start_response(bodies, rodata, relocs)
    check_diagnostic_event(bodies)
    check_mac_id(bodies)
    check_pdev_routes(bodies, symbols, relocs)
    check_pdev_inputs(bodies, relocs)
    check_init_inputs(bodies)
    check_init_chain_masks(bodies)
    check_init_peer_metadata(bodies)
    text_code = section_bytes(tool, module, '.text')
    check_init_callbacks(bodies, symbols, text_code, relocs)
    check_kiwi_init_and_pdev_closure(bodies, symbols, text_code, relocs)
    check_extension_order(bodies, rodata)
    check_preferred_mode(bodies, rodata)
    check_kiwi_runtime_mode(bodies, symbols, data)
    check_kiwi_cookie_conversion(bodies)
    check_mac_phy(bodies, rodata)
    check_management_rx(bodies, relocs)
    check_join_sync(bodies)
    check_band_chains(rodata, relocs, bodies)
    check_vdev_streams(bodies, rodata)
    check_lengths(bodies)


def scan_diag_lengths(text, name):
    require(re.search(r'events by identifier: .*0x1d011 x15\b', text), f'{name} check scan diagnostic count')
    rows = re.findall(r'scan diag (\d+): \+\d+ ms visits \d+ bytes (\d+) TLV 0x11 len (\d+) header 00000000 00000000', text)
    require([int(row[0]) for row in rows] == list(range(3, 15)), f'{name} check retained diagnostic headers')
    require(all(int(total) == int(n) + 4 for _, total, n in rows), f'{name} check diagnostic TLV lengths')
    return [int(n) for _, _, n in rows]


def check_logs(directory):
    digests = set()
    baseline = directory / 'boot46-wifi.log'
    lengths = None
    if baseline.is_file():
        scan = baseline.read_text(errors='replace')
        require('step 611: done' in scan, 'check Boot 46 scan completion')
        lengths = scan_diag_lengths(scan, baseline.name)
        print(f'Boot 46 scan completed, retained diagnostic byte-array sizes: {lengths}')
    for boot, queues, phy in [('51', 17, 'legacy'), ('51b', 0, 'legacy'), ('51c', 17, 'HT')]:
        name = f'boot{boot}-retry1-wifi.log'
        raw = (directory / name).read_bytes()
        digest = hashlib.sha256(raw).hexdigest()
        require(digest not in digests, f'duplicate log {name}')
        digests.add(digest)
        text = raw.decode(errors='replace')
        require('version 3.129, 5 message(s) out, 2 in (types 0 0x30 0 0), 0 peer map(s)' in text,
                f'{name} check HTT version and PPDU format summary')
        require('caps rfChains 2 chainMask 0' in text and
                'events by identifier: 0x3 x1, 0x1 x1, 0x4009 x1, 0x4022 x1,' in text and
                'extB 1576 ext2B 1280 extErr ok hwMode 5 phyMap 0x3 bands 2' in text and
                'WMI_INIT wire length 376 bytes' in text, f'{name} check recorded capability sequence and INIT size')
        require(re.findall(r'hwModeRow\[\d+\]: id=(\d+) phyMap=', text) == ['0', '5', '8'],
                f'{name} check available hardware modes')
        slices = re.findall(r'WMI_INIT (?:head|tail) \+([0-9a-f]{3}): ((?:[0-9a-f]{8} ){8})', text)
        require([(int(offset, 16), [int(word, 16) for word in words.split()]) for offset, words in slices] == [
            (0, [1, 0x004a001c, 0x01000000, 0x58c, 0x5f414351, 0x4c4d, 0, 0]),
            (0x20, [0, 0x004b014c, 5, 16, 5, 5, 2, 32]),
            (0x138, [0x32, 16, 0, 0, 0, 0, 0, 0]),
            (0x158, [0, 0, 0, 0, 4, 2, 0, 0x00120000]),
        ], f'{name} check retained INIT slices against testKiwiInitReplay')
        require('peerMetaV1 1 ext2 1 peerMeta 1(eff 2)' in text, f'{name} check peer metadata summary')
        # Boot 51's old logger printed W9..12. Only its fourth value is a chain mask.
        rows = re.findall(r'macPhyRow\[(\d+)\]: mode=(\d+) pdev=(\d+) phy=0 bands=0x3 '
                          r'ch2g=0x103fffa/0xc210010f ch5g=0xfffa/0x3 ', text)
        require(rows == [('0', '0', '1'), ('1', '5', '1')], f'{name} check original MAC/PHY W9..12')
        current = scan_diag_lengths(text, name)
        if lengths is None:
            print('Boot 46 log unavailable, comparing retained scan sizes within Boot 51 series only')
            lengths = current
        require(current == lengths, f'{name} diagnostic scan sizes differ from baseline')
        samples = re.findall(r'VDEV \+(2|7) ms before TX BHI [0-9a-f]+/[0-9a-f]+ events (\d+) last (0x[0-9a-f]+)', text)
        require(len(samples) == 2 and [s[0] for s in samples] == ['2', '7'] and samples[0][1:] == samples[1][1:],
                f'{name} check WMI counts and event IDs during assertion interval')
        patterns = [r"the firmware's own manager\)", r'piano-wifi-l6pre=0x5bf\)', r'rings announced 4 of 6',
                    r'association probe: AP matched', r'before VDEV: BHI err cafecace \(cafecace cafecace cafecace\)',
                    rf'kiwi VDEV bytes 184 .*freq 2462 .*queues {queues}\b', rf'the PHY: {phy} ',
                    r'VDEV response: BHI err cafecace \(cafecace cafecace cafecace\)',
                    r'start response: status 0 .*after 37 ms', r'VDEV \+2 ms before TX BHI cafecace/cafecace',
                    r'VDEV \+7 ms before TX BHI 014fbff9/000004d8', r'pre-TX firmware assertion signature',
                    r'0 frame\(s\) built, 0 queued, 0 completed, 0 acknowledged', r'delete timed out']
        for pattern in patterns:
            match = re.search(pattern, text)
            require(match, f'{name} missing ordered evidence {pattern}')
            text = text[match.end():]
        print(f'{name} {phy}, queues={queues}, RBM=4, BHI changed in (+2,+7] ms, auth queued=0, '
              f'WMI count unchanged at {samples[0][1]}, last={samples[0][2]}')


def check_factory_ini(path):
    if not path.is_file():
        return
    lines = [line.split('#', 1)[0].strip() for line in path.read_text(errors='replace').splitlines()]
    entries = {}
    for line in lines:
        if line == 'END':
            break
        if '=' in line:
            k, v = (part.strip() for part in line.split('=', 1))
            entries[k] = v
    require(entries.get('GROEnable') == '1', 'check factory GROEnable=1')
    require('dp_rx_hash' not in entries and 'LROEnable' not in entries, 'check factory dp_rx_hash/LROEnable defaults')
    print('Factory WCNSS_qcom_cfg.ini: GROEnable=1, dp_rx_hash/LROEnable unset (compiled defaults 1/0); '
          'live Android WMI capture still uncollected')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--dump', type=Path, default=ROOT.parent / 'muyu-private-dump')
    parser.add_argument('--objdump', default=shutil.which('llvm-objdump') or '/opt/homebrew/opt/llvm/bin/llvm-objdump')
    args = parser.parse_args()
    check_stock(args.objdump, args.dump / 'os4040/modules/wifi-ref')
    check_factory_ini(args.dump / 'os4040/firmware/kiwi/WCNSS_qcom_cfg.ini')
    check_logs(args.dump)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
