#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline WCN7850 RXDMA comparison. Compile pinned qwz definitions and packet builders
with synthetic ring addresses, then compare the port's real builders and saved Q6 logs.
No device or network access. Historical findings are in docs/wifi/wifi-history.toml.
"""
import argparse
import hashlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
WIFI = ROOT / 'drivers/soc/wifi/PianoWifi'
REV = 'e1004a864b5a9a519eb2b0f63988b7e2184ba020'
PINS = {
    'qwz.c': '9c3bf7490f8a9afa35512a1d792c5201a09c4422fd7d2546587b9135105c74da',
    'qwzreg.h': '149ff3b6da0f9247a483cdb6277f7c7692a25f6757a8ac3aceac7de7255565db',
    'qwzvar.h': '4689a4809d58c19423f3f1a893e306b6caff293b8579ad4a02a0227cc6e90629',
}


def check(condition, message):
    if not condition:
        raise ValueError(message)


def pinned(folder, name):
    raw = (folder / name).read_bytes()
    check(hashlib.sha256(raw).hexdigest() == PINS[name], f'{name}: expected OpenBSD src {REV}')
    return raw.decode()


def reference(folder):
    # Extract only after checking all hashes. Keep upstream source out of the tree.
    c, reg, var = (pinned(folder, name) for name in PINS)
    headers = reg + '\n' + var

    def block(start, end, source=headers):
        i = source.index(start)
        return source[i:source.index(end, i)] + '\n'

    def declaration(name):
        return re.search(r'(?ms)^' + name + r' \{.*?^}[^;]*;', headers)[0] + '\n'

    defs = r"""
#include <stddef.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
typedef uint64_t bus_addr_t;
#define __packed __attribute__((packed))
#define __aligned(n) __attribute__((aligned(n)))
#define IEEE80211_ADDR_LEN 6
#define BIT(n) (1u << (n))
#define GENMASK(h,l) ((UINT32_MAX >> (31-(h))) & (UINT32_MAX << (l)))
#define FIELD_PREP(m,v) (((uint32_t)(v) << __builtin_ctz(m)) & (m))
#define DNPRINTF(...) ((void)0)
"""
    for name in ('RX_BE_PADDING0_BYTES HAL_RX_BE_PKT_HDR_TLV_LEN DP_RXDMA_BUF_RING_SIZE '
                 'DP_RXDMA_REFILL_RING_SIZE DP_RXDMA_ERR_DST_RING_SIZE DP_SW2HW_MACID '
                 'HAL_SRNG_INT_TIMER_THRESHOLD_RX HAL_SRNG_INT_TIMER_THRESHOLD_OTHER '
                 'HAL_SRNG_INT_BATCH_THRESHOLD_OTHER HAL_ADDR_LSB_REG_MASK HAL_ADDR_MSB_REG_SHIFT '
                 'HAL_SRNG_FLAGS_MSI_SWAP HAL_SRNG_FLAGS_RING_PTR_SWAP HAL_SRNG_FLAGS_DATA_TLV_SWAP '
                 'HAL_SRNG_FLAGS_LOW_THRESH_INTR_EN WMI_TLV_CMD ATH12K_IPV4_TH_SEED_SIZE ATH12K_IPV6_TH_SEED_SIZE').split():
        defs += re.search(r'(?m)^#define\s+' + name + r'\b.*', headers)[0] + '\n'
    defs += block('struct htt_ppdu_stats_cfg_cmd {', '#define HTT_PPDU_STATS_TAG_PKTLOG')
    defs += block('enum wmi_tlv_tag {', 'WMI_TAG_LRO_INFO_CMD,') + 'WMI_TAG_LRO_INFO_CMD };\n'
    defs += 'enum { ' + block('WMI_GRP_MISC ', ',', reg) + ', ' + block(
        'WMI_ECHO_CMDID =', 'WMI_LRO_CONFIG_CMDID,') + 'WMI_LRO_CONFIG_CMDID };\n'
    defs += declaration('struct ath12k_wmi_pdev_lro_config_cmd')
    defs += block('#define HTT_SRNG_SETUP_CMD_INFO0_MSG_TYPE', 'struct htt_srng_setup_cmd {')
    defs += block('#define HTT_RX_RING_SELECTION_CFG_CMD_INFO0_MSG_TYPE', 'enum htt_rx_filter_tlv_flags {')
    defs += block('#define HTT_RX_FP_DATA_FILTER_FLASG3 ', '#define HTT_RX_MD_DATA_FILTER_FLASG3 ')
    for name in ('hal_ring_type htt_h2t_msg_type htt_srng_ring_type htt_srng_ring_id htt_rx_filter_tlv_flags '
                 'htt_rx_ctrl_pkt_filter_tlv_flags2 htt_rx_data_pkt_filter_tlv_flasg3').split():
        defs += declaration('enum ' + name)
    for name in ('ath12k_buffer_addr hal_wbm_buffer_ring rx_mpdu_desc rx_msdu_desc hal_reo_entrance_ring '
                 'hal_reo_dest_ring hal_desc_header rx_msdu_ext_desc hal_rx_msdu_details hal_rx_msdu_link '
                 'rx_msdu_end_qcn9274 rx_mpdu_start_qcn9274 rx_pkt_hdr_tlv hal_rx_desc_wcn7850 '
                 'ath12k_htc_hdr htt_srng_setup_cmd htt_rx_ring_selection_cfg_cmd htt_rx_ring_tlv_filter '
                 'hal_srng_params').split():
        defs += declaration('struct ' + name)
    # Actual qwz control flow for the four setup and two filter messages. Substitute
    # OS allocation, HTC submission, SRNG metadata and registers, never real DMA.
    defs += (ROOT / 'tools/wifi/qwz/qwz-rxdma-shim.h').read_text()
    for name in ['qwz_hw_wcn7850_get_rx_desc_size', 'qwz_dp_tx_get_ring_id_type', 'qwz_dp_tx_htt_srng_setup',
                 'qwz_dp_tx_htt_h2t_ppdu_stats_req', 'qwz_dp_tx_htt_rx_filter_setup',
                 'qwz_dp_rxdma_ring_sel_config_wcn7850', 'qwz_dp_rx_htt_setup']:
        start = c.index(name + '(')
        defs += ('uint32_t ' if name.startswith('qwz_hw') else 'int ') + c[start:c.index('\n}', start)+2] + '\n'
    defs += r"""
int main(void) {
    struct qwz_softc s = {0};
    s.hw_params.rx_mac_buf_ring = 1;
    s.hw_params.num_rxmda_per_pdev = 2;
    s.hw_params.num_rxdma_dst_ring = 1;
    s.hal.hal_desc_sz = qwz_hw_wcn7850_get_rx_desc_size();
    s.dp.rx_mac_buf_ring[0].ring_id = 1;
    s.dp.rx_mac_buf_ring[1].ring_id = 2;
    s.dp.rxdma_err_dst_ring[0].ring_id = 3;
    for (int i=0; i<4; i++) s.hal.srng_list[i].idx = i;
    typedef struct hal_rx_desc_wcn7850 rx;
    printf("desc %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu %zu\n",
        sizeof(rx), offsetof(rx,msdu_end_tag), offsetof(rx,mpdu_start_tag), offsetof(rx,pkt_hdr_tlv),
        offsetof(rx,msdu_end.info5), offsetof(rx,msdu_end.info10), offsetof(rx,msdu_end.info11),
        offsetof(rx,msdu_end.info13), offsetof(rx,msdu_end.info14), offsetof(rx,mpdu_start.info2),
        offsetof(rx,mpdu_start.sw_peer_id), sizeof(struct hal_reo_dest_ring), sizeof(struct hal_rx_msdu_link));
    typedef struct ath12k_wmi_pdev_lro_config_cmd hash_cmd;
    printf("hash %#x %#x %zu %zu %zu %zu\n", WMI_LRO_CONFIG_CMDID, WMI_TAG_LRO_INFO_CMD,
           sizeof(hash_cmd), offsetof(hash_cmd, th_4), offsetof(hash_cmd, th_6), offsetof(hash_cmd, pdev_id));
    if (qwz_dp_rx_htt_setup(&s)) return 1;
    return qwz_dp_tx_htt_h2t_ppdu_stats_req(&s, HTT_PPDU_STATS_TAG_DEFAULT, 0);
}
"""
    return defs


def decode(text, tag):
    return [[int(x, 16) for x in row.split()[1:]] for row in text.splitlines() if row.startswith(tag + ' ')]


def compare(ref, port):
    shape = ref.splitlines()[0]
    check(shape == port.splitlines()[0], 'descriptor layout mismatch')
    print('Shared full descriptor, offsets, REO/link sizes:', shape)
    setup = decode(port, 'htt')
    filters = decode(port, 'filter')
    q = decode(ref, 'htt')
    check(ref.splitlines()[1] == 'hash 0x1d010 0x1aa 80 12 32 76', 'LRO config command layout')
    lro = decode(port, 'lro')
    check(len(lro) == 1 and lro[0] == [0x1d010, 0x01aa004c, 0, 0] + list(range(1, 17)) + [0],
          'port LRO/RX hash WMI layout')
    print('qwz/port RX hash: cmd/tag/bytes/IPv4/IPv6/pdev', ref.splitlines()[1], '-> WMI 84 B exact')
    ppdu = decode(port, 'ppdu')
    check(q[6:] == [[0x0e670211], [0x0e670411]] and ppdu == q[6:], 'PPDU stats messages')
    print('qwz/port PPDU stats:', *(f'{m[0]:08x}' for m in q[6:]))
    q = q[:6]
    check(len(setup) == 7 and len(filters) == 8, 'unexpected message count')
    check([len(x) for x in q] == [13]*4 + [17]*2, 'qwz wire sizes')
    check([x[0] for x in setup] == [0x0205000b, 0x0100010b, 0x0007010b, 0x0101010b,
                                    0x0100020b, 0x0007020b, 0x0101020b], 'port SRNG ordering')
    for i, j in enumerate([0, 1, 4, 2]):
        a, b = q[i], setup[j]
        check(a[0] == b[0] and len(b) == 13 and a[8:11] == b[8:11], 'SRNG identity/MSI')
        check(a[3] >> 16 == b[3] >> 16, 'entry size or loop flag')
        print(f'0x0b W0={a[0]:08x}  W3 W11 W12 qwz/port:',
              ' '.join(f'{a[k]:08x}/{b[k]:08x}' for k in (3, 11, 12)))
    for mac in range(2):
        a = q[4 + mac]
        for mode, name in enumerate(('Port72', 'Kiwi112', 'KiwiMode4', 'Qwz68')):
            b = filters[2*mode + mac]
            expected_words = 18 if mode == 0 else 17 if mode == 3 else 28
            check(len(b) == expected_words, f'port selection size {name}')
            diff = [k for k in range(len(a)) if a[k] != b[k]]
            expected_diff = [0] if mode == 0 else [] if mode == 3 else [0, 5, 7, 11]
            check(diff == expected_diff and not any(b[len(a):]), name)
            if not mac:
                print(f'0x0c qwz/{name} bytes {4*len(a)}/{4*len(b)}',
                      'exact' if not diff else ' '.join(f'W{k}={a[k]:08x}/{b[k]:08x}' for k in diff))
    mon = decode(port, 'mon')
    check(len(mon) == 2 and all(m == [0x0801010c + i*256, 1408] + [0]*9 + [0x20] + [0]*16
                               for i, m in enumerate(mon)), 'MON_STATUS filter')
    print('Port only: RXDMA_DST pdev 2 and two MON_STATUS setup/filter pairs')
    probe_lines = [line for line in port.splitlines()
                   if line.startswith(('refill ', 'exception ', 'reo ', 'wbm ', 'err '))]
    check(probe_lines == [
        'refill posted=16383 free=8222 held=0',
        'exception repost=2 sw2wbm_head=8',
        'reo reason=0 delivered=0',
        'reo reason=1 delivered=1',
        'wbm link_type repost=0',
        'wbm rbm0 repost=0',
        'err seen=1 tail_words=8 repost=0',
    ], f'unexpected probe results: {probe_lines}')
    for line in probe_lines:
        print(line)


def row(text, label):
    matches = re.findall(r'(?m)q6 ' + label + r': ((?:[0-9a-f]{8} ){7}[0-9a-f]{8})\s*$', text)
    check(len(matches) == 1, f'expected one row for {label}')
    return [int(v, 16) for v in matches[0].split()]


def replay(text, number, probe):
    def refill(idx, off):
        return row(text, rf'refill\[{idx}\] @\w+ \[\+{off:02x}\]')

    # Use the recorded pointer-table start as a single input to httPlan. Check
    # all remaining addresses, capacities and strides against independent rows.
    shared = refill(3, 0)
    foreign = refill(0, 0)
    regions = re.findall(r'region 0: (\d+) KiB of host memory at (0x[0-9a-f]+)', text)
    check(regions, 'missing QMI region')
    size, start = regions[-1]
    lo = int(start, 16)
    hi = lo + int(size) * 1024
    check(lo <= foreign[2] < hi <= shared[2], 'refill[0]/[3] ownership ranges')
    setup = decode(probe(shared[4]), 'htt')
    check(shared[2:8] == setup[0][1:3] + setup[0][4:8] and
          refill(3, 32)[0] == (setup[0][3] & 0xffff), 'shared refill address/size')
    check(refill(0, 64)[6] == refill(0, 96)[2] == 0, 'unexpected refill[0] bindings')
    bindings = [refill(3, 64)[6], refill(3, 96)[2]]
    matches = re.findall(r'q6 rx ring @(\w+) ctx (\w+) idx (\d+) \[\+00\]', text)
    rings = {(int(c, 16), int(i)): int(a, 16) for a, c, i in matches}
    contexts = sorted({c for c, _ in rings})
    check(len(contexts) == 2 and len(rings) == len(matches) == 10, 'RX contexts')
    for mac, ctx in enumerate(contexts):
        check(bindings[mac] == rings[ctx, 2], 'refill binding')
        for idx in range(5):
            addr = rings[ctx, idx]
            check(addr == ctx + 0x2c8 + idx*0x78, 'Q6 RX ring stride')
            prefix = rf'rx ring @{addr:08x} ctx {ctx:08x} idx {idx} '
            base = row(text, prefix + r'\[\+00\]')
            info = row(text, prefix + r'\[\+20\]')
            if idx in (2, 4):
                cmd = setup[mac*3 + (1 if idx == 2 else 3)]
                check(base[4:6] == cmd[1:3] and info[0:2] == cmd[4:6], 'ring base or HP')
                check(base[6] == (cmd[3] & 0xffff)//2, 'ring capacity')
                check(info[5] == (1408 if idx == 4 and number >= 64 else 2048), 'buffer size')
            else:
                check(0x01400000 <= base[4] < 0x01600000 and info[0] == 0, 'internal ring')
            if idx == 1:
                timer = row(text, prefix + r'\[\+40\]')
                check((info[6] >> 16) & 255 == 8 and timer[5:7] == [0x1851318, addr], 'idx1 callback')
            if mac == 0 and idx == 1:
                internal = base
    sp80, spa0, spe0 = [row(text, rf'sp \w+ \[\+{off}\]') for off in ('80', 'a0', 'e0')]
    ctx = contexts[0]
    check(sp80[2:4] == [ctx, ctx + 0xaf4] and sp80[7] == internal[3] and
          spa0[3] == rings[ctx, 1] and sp80[4] == spe0[0], 'stack vs internal RX ring')
    slots = []
    if number >= 64:
        hw0 = row(text, rf'rx_ring\[1\].hw @{internal[3]:08x} \[\+020\]')
        check(hw0[0] == 0x0147f318 and hw0[2] == 0xe0943018 and hw0[7] == 0x003e003e, 'idx1 hw state')
        data = []
        for offset in range(0, 128, 32):
            data += row(text, rf'rx_ring\[1\].ring @{internal[4]:08x} \[\+{offset:03x}\]')
        for i in range(12):
            check((data[2*i + 1] >> 8) & 0xf == 4, 'idx1 slot RBM')
            if i:
                check(data[2*i] == data[2*(i - 1)] + 0x3c0, 'idx1 buffer stride')
        check(data[24:32] == data[0:8], 'idx1 12-buffer pool wrap')
        slots = [i for i in range(16) if data[2*i:2*i+2] == spe0[:2]]
        check(slots == [7], 'internal descriptor match in first 16 slots')
        tail_e0 = row(text, r'rx_ctxt_tail @\w+ \[\+0e0\]')
        check(tail_e0[5] == 0x000c000c, 'rx_ctxt idx1 pool counts')
        dst0 = row(text, rf'dst_ring\[0\] @{ctx + 0x610:08x} \[\+00\]')
        dst0_hw60 = row(text, rf'dst_ring\[0\].hw @{dst0[1]:08x} \[\+060\]')
        check(dst0_hw60[3:5] == [0x00d80000, 0x000000d8], 'dst_ring[0] hw pointers')
    lr = re.findall(r'q6 bt #\d+: fp=\w+ lr=(\w+)', text)
    snaps = re.findall(r'ring snap \d+: .*?refill tail (\d+), mac heads (\d+/\d+), err heads (\d+/\d+), status tails (\d+/\d+)', text)
    check(len(snaps) == (12 if number == 63 else 9) and
          set(snaps) == {('8222', '0/0', '0/0', '0/0')}, 'scan snapshots changed')
    check(len(lr) == 12 and '0x1c01bfc:0x1cbbedc, line#845' in text, 'Q6 assertion or stack missing')
    check('rings announced 7 of 7' in text and 'status buffers given back 0; error entries 0' in text,
          'missing ring counters')
    if number >= 64:
        check('REO/EXC/REL 0/0/0' in text and 'VDEV +7 ms before TX BHI 014fbff9/000004d8' in text,
              'missing pre-TX assertion')
    print(f'Boot {number}: QMI range [{lo:#x},{hi:#x}), refill[0]={foreign[2]:#x}, '
          f'refill[3]={shared[2]:#x} -> both idx2, idx4 bytes={2048 if number == 63 else 1408}')
    print(f'  ctx0.idx1 stack pair={spe0[0]:08x}/{spe0[1]:08x}, '
          f"matching sampled slots={slots if slots else 'not captured'}, "
          f'scan samples={len(snaps)} tail/mac/err/status={sorted(set(snaps))}')
    return lr, spe0[:2]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--src', type=Path, default=ROOT.parent / 'muyu-build/qwz-ref' / REV)
    ap.add_argument('--dump', type=Path, help='optional directory with boot63..65-wifi.log')
    ap.add_argument('--sanitize', action='store_true')
    args = ap.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        t = Path(tmp)
        (t/'ref.c').write_text(reference(args.src))
        subprocess.run([sys.executable, WIFI.parent/'board-header.py', ROOT/'boards/muyu/board.toml',
                        t/'MuyuWifiBoard.h'], check=True)
        flags = ['-fsanitize=address,undefined', '-fno-sanitize-recover=all'] if args.sanitize else []
        subprocess.run(['clang', '-std=c11', *flags, t/'ref.c', '-o', t/'ref'], check=True)
        subprocess.run(['clang++', '-std=c++20', '-Wall', '-Wextra', '-Werror', *flags, '-I', t, '-I', WIFI,
                        '-I', WIFI.parent/'include', '-I', ROOT/'drivers/common/include',
                        ROOT/'tools/wifi/qwz/qwz-rxdma-port.cpp', '-o', t/'port'], check=True)

        def probe(addr):
            return subprocess.check_output([t/'port', hex(addr)], text=True)

        compare(subprocess.check_output([t/'ref'], text=True), probe(0x90000000))
        if args.dump:
            traces = [replay((args.dump/f'boot{n}-wifi.log').read_text(errors='replace'), n, probe)
                      for n in (63, 64, 65)]
            check(traces[0] == traces[1] == traces[2], 'stack LR sequence or descriptor differs')
            print('All three LR sequences and stack descriptor pairs match.')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(str(error))
