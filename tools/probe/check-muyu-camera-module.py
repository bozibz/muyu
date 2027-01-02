#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Cross-check O81 module declarations, kernel type metadata, live FDT and Android probe logs offline."""
import argparse
import hashlib
import json
from pathlib import Path
import runpy
import struct
import subprocess
import tempfile
import zlib

HERE = Path(__file__).resolve().parent
ROUTES = runpy.run_path(str(HERE / 'check-muyu-peripherals.py'))
words, strings = ROUTES['words'], ROUTES['strings']


def need(ok, message):
    if not ok:
        raise ValueError(message)


def region(buf, offset, size):
    need(0 <= offset <= offset + size <= len(buf), 'record outside section')
    return buf[offset:offset + size]


def read_module(blob, rear):
    """Only read the V5 O81 records used in the check. Never export sensor register tables."""
    need(blob[:28] == b'QTI Chromatix Header'.ljust(28, b'\0'), 'unexpected header')
    need(zlib.crc32(blob[:-4]) == struct.unpack_from('<I', blob, len(blob)-4)[0], 'module CRC')
    blob = blob[:-4]
    need(struct.unpack_from('<II', blob, 28) == (len(blob), 5), 'module size or version')
    offset, n = struct.unpack_from('<II', blob, 0xa0)
    need(offset == 0xa8 and n == 4, 'unexpected V5 layout')
    sections = {}
    end = offset + n * 12
    for kind, start, size in struct.iter_unpack('<III', region(blob, offset, n * 12)):
        need(kind not in sections and start == end and size, 'overlapping or duplicate section')
        sections[kind] = region(blob, start, size)
        end += size
    need(end == len(blob) and set(sections) == {0, 1, 2, 3}, 'module sections')
    data, indices = sections[1], sections[3]
    roots = [row for row in struct.iter_unpack('<I32s6I', sections[0])
             if row[1].rstrip(b'\0') == b'sensorDriverData']
    need(len(roots) == 1 and roots[0][-2] == 720, 'expected one O81 sensorDriverData')
    sensor = region(data, *roots[0][-3:-1])
    need(len(indices) % 16 == 0, 'incomplete symbol table')

    def payload(symbol, size):
        need(0 < symbol <= len(indices) // 16, 'invalid symbol reference')
        idx, pos, length, source = struct.unpack_from('<4I', indices, 16 * (symbol - 1))
        need(idx == symbol and size == length and 0 < source <= symbol, 'invalid array reference')
        # Repeated values may refer to a previously stored scalar.
        need(struct.unpack_from('<4I', indices, 16 * (source - 1)) == (source, pos, length, source),
             'inconsistent shared scalar')
        return region(data, pos, length)

    def array(buf, at, fmt):
        count, ref = struct.unpack_from('<II', buf, at)
        need(0 < count <= 4096, 'unexpected array count')
        return list(struct.iter_unpack(fmt, payload(ref, count * struct.calcsize(fmt))))

    name_len, name_ref = struct.unpack_from('<II', sensor, 0x0c)
    name = payload(name_ref, name_len)
    need(name.endswith(b'\0') and name.count(b'\0') == 1, 'invalid sensor model')
    need(blob[0x58:0x98].rstrip(b'\0') == b'com.qti.sensormodule.' + name[:-1], 'module name mismatch')
    addr, a, v, reg, expected, mask, speed = struct.unpack_from('<7I', sensor, 0x2c)
    need((a, v) == (2, 2) and mask in (0xffff, 0xffffffff), 'unexpected ID framing')
    up = array(sensor, 0x58, '<3I')
    down = array(sensor, 0x60, '<3I')
    result = dict(model=name[:-1].decode('ascii'), address=addr, register=reg, expected=expected,
                  word_bytes=v, speed=speed, up=up, down=down)
    if not rear:
        return result

    # For each mode, check the main RAW10 packet against independently
    # referenced width, height and timing register settings. Keep the
    # secondary packet distinct, even when its samples are also ten bits.
    modes = []
    table = payload(struct.unpack_from('<I', sensor, 0x11c)[0], 24)
    xreg, yreg, frame_reg = struct.unpack_from('<3I', sensor, 0x78)
    line_reg, = struct.unpack_from('<I', sensor, 0x8c)
    need((xreg, yreg, frame_reg, line_reg) == (0x034c, 0x034e, 0x0340, 0x0342), 'mode register map')
    for mode, in array(table, 8, '<380s'):
        packets = array(mode, 28, '<19I')
        primary, = [s for s in packets if s[2] == 0x2b]
        w, h, bits = primary[5:8]
        need(bits == 10 and 8 <= w <= 16384 and 8 <= h <= 16384 and not (w % 4 or h % 2),
             'invalid packed RAW10 geometry')
        line, frame = struct.unpack_from('<II', mode, 44)
        registers = {}
        for row in array(mode, 116, '<10I'):
            addr = row[2]
            if addr in (xreg, yreg, frame_reg, line_reg):
                need(addr not in registers and row[3] == 1 and row[5:7] == (2, 2), 'mode setting')
                registers[addr], = struct.unpack('<I', payload(row[4], 4))
        need(registers == {xreg: w, yreg: h, frame_reg: frame, line_reg: line}, 'mode and register mismatch')
        modes.append(dict(width=w, height=h, csi_type=primary[2], bits=bits,
                          other_types=[s[2] for s in packets if s[2] != 0x2b]))
    result['modes'] = modes
    return result


def camera_btf(blob):
    """Return just the ELF64 camera module's type metadata. Never load the module."""
    need(blob[:6] == b'\x7fELF\x02\x01' and struct.unpack_from('<HH', blob, 16) == (1, 183),
         'expected an AArch64 relocatable camera module')
    start, = struct.unpack_from('<Q', blob, 40)
    width, count, names = struct.unpack_from('<3H', blob, 58)
    need(width == 64 and 0 < names < count, 'ELF section header')
    rows = list(struct.iter_unpack('<IIQQQQIIQQ', region(blob, start, count * width)))
    table = region(blob, *rows[names][4:6])
    btf, = [region(blob, *row[4:6]) for row in rows if row[1] == 1 and table.startswith(b'.BTF\0', row[0])]
    return btf


def verify_types(btf):
    magic, version, flags, header, off, size, names, length = struct.unpack_from('<HBB5I', btf)
    need((magic, version, flags) == (0xeb9f, 1, 0) and header >= 24, 'BTF header')
    types, pool = region(btf, header + off, size), region(btf, header + names, length)
    records = []
    pos = 0
    while pos < size:
        name, info, width = struct.unpack_from('<3I', types, pos)
        n, kind = info & 0xffff, (info >> 24) & 31
        need(0 < kind <= 19, 'unsupported BTF type')
        extra = {1: 4, 3: 12, 4: 12*n, 5: 12*n, 6: 8*n, 13: 8*n, 14: 4, 15: 12*n, 17: 4, 19: 12*n}
        pos += 12
        if kind == 6 and width == 4:
            records.append((name, list(struct.iter_unpack('<II', region(types, pos, 8*n)))))
        pos += extra.get(kind, 0)
    need(pos == size, 'incomplete BTF type')
    # Split BTF includes the base kernel string length in all name offsets.
    # Require the same base for all three enums and all selected members.
    expected = {
        'msm_camera_power_seq_type': {0: 'SENSOR_MCLK', 1: 'SENSOR_VANA', 2: 'SENSOR_VDIG', 3: 'SENSOR_VIO',
                                      6: 'SENSOR_CUSTOM_REG1', 7: 'SENSOR_CUSTOM_REG2', 8: 'SENSOR_RESET', 13: 'SENSOR_BOB'},
        'i2c_freq_mode': {0: 'I2C_STANDARD_MODE', 1: 'I2C_FAST_MODE', 2: 'I2C_CUSTOM_MODE', 3: 'I2C_FAST_PLUS_MODE'},
        'camera_sensor_i2c_type': {0: 'CAMERA_SENSOR_I2C_TYPE_INVALID', 1: 'CAMERA_SENSOR_I2C_TYPE_BYTE',
                                  2: 'CAMERA_SENSOR_I2C_TYPE_WORD', 3: 'CAMERA_SENSOR_I2C_TYPE_3B'},
    }
    bases = set()
    for name, required in expected.items():
        marker = name.encode() + b'\0'
        need(pool.count(marker) == 1, 'missing or ambiguous type ' + name)
        candidates = []
        for address, items in records:
            base = address - pool.index(marker)
            values = {v: s - base for s, v in items}
            if base >= 0 and len(values) == len(items) and all(
                    v in values and values[v] >= 0 and pool.startswith(label.encode() + b'\0', values[v])
                    for v, label in required.items()):
                candidates.append(base)
        need(len(candidates) == 1, 'unconfirmed camera enum ' + name)
        bases.add(candidates[0])
    need(len(bases) == 1, 'inconsistent split BTF')
    return expected['msm_camera_power_seq_type']


def contract(modes):
    with tempfile.TemporaryDirectory() as tmp:
        exe = Path(tmp) / 'camera'
        subprocess.run(['c++', '-std=c++20', '-Wall', '-Wextra', '-Werror',
                        HERE / 'muyu-camera-contract.cpp', '-o', exe], check=True)
        sizes = ''.join(f"{m['width']} {m['height']}\n" for m in modes)
        return json.loads(subprocess.check_output([exe], input=sizes, text=True))


def check_cci(nodes, board):
    address = '/soc/qcom,cci0@ac15000'
    sensor = nodes[address+'/qcom,cam-sensor0']
    cci = nodes[address]
    phandles = {words(n['phandle'])[0]: p for p, n in nodes.items() if 'phandle' in n}
    rate, source, branch, sda, scl = board['cci']
    need('qcom,cci' in strings(cci['compatible']) and words(cci['cell-index']) == [0] and
         words(cci['reg']) == [0xac15000, 0x1000] and words(sensor['cci-master']) == [1],
         'rear CCI block')
    camcc, _ = words(sensor['clocks'])
    need(words(cci['clocks']) == [camcc, source, camcc, branch] and words(cci['clock-rates']) == [rate, 0]
         and strings(cci['clock-names']) == ['cci_0_clk_src', 'cci_0_clk'], 'CCI clock mismatch')
    domain, = words(cci['gdscr-supply'])
    gdsc = nodes[phandles[domain]]
    need(words(sensor['cam_clk-supply']) == [domain] and words(gdsc['reg']) == [0xadf32bc, 4]
         and strings(gdsc['regulator-name']) == ['cam_cc_titan_top_gdsc']
         and strings(gdsc.get('status', b'ok\0')) in (['ok'], ['okay']), 'CCI power provider')
    fast = nodes[address+'/qcom,i2c_fast_plus_mode']
    keys = ('thigh', 'tlow', 'tsu-sto', 'tsu-sta', 'thd-dat', 'thd-sta', 'tbuf', 'trdhld', 'tsp')
    need(strings(fast['status']) in (['ok'], ['okay']) and words(fast['cci-clk-src']) == [rate]
         and words(fast['hw-scl-stretch-en']) == [0] and
         all(words(fast['hw-'+k]) == [x] for k, x in zip(keys, board['timing'], strict=True)), 'CCI timing')
    gpio, mclk, _, _, reset, _ = words(sensor['gpios'])
    for node, state, pins in [(cci, 'm1_active', {sda: 'cci_i2c_sda1', scl: 'cci_i2c_scl1'}),
                              (sensor, 'cam_default', {mclk: 'cam_mclk', reset: 'gpio'})]:
        index = strings(node['pinctrl-names']).index(state)
        groups = words(node['pinctrl-'+str(index)])
        need(len(groups) == len(pins), 'missing pinctrl route')
        found = {}
        for handle in groups:
            path = phandles[handle]
            need(path.rsplit('/', 1)[0] == phandles[gpio], 'unexpected pin controller')
            mux, config = nodes[path+'/mux'], nodes[path+'/config']
            pin, = strings(mux['pins'])
            need(config['pins'] == mux['pins'] and 'bias-disable' in config, 'unexpected pin state')
            need(words(config['drive-strength']) == [2 if pin == 'gpio'+str(reset) else 4], 'pin drive')
            found[pin], = strings(mux['function'])
        need(found == {'gpio'+str(pin): fn for pin, fn in pins.items()}, 'pin function mismatch')


def check_modules(board, rear, front, enum):
    for where, module in [('rear', rear), ('front', front)]:
        name, addr, reg, chip = board[where]
        need([module[k] for k in ('model', 'address', 'register', 'expected')]
             == [name, addr * (2 if where == 'rear' else 1), reg, chip], where+' identity')
    need(rear['speed'] == 3, 'rear CCI speed')
    names = {1: 'cam_vana', 2: 'cam_vdig', 3: 'cam_vio', 6: 'cam_v_custom1', 13: 'cam_bob'}
    for direction in ('up', 'down'):
        rows = board[direction]
        need([(k, v, ms) for k, v, ms, _ in rows] == rear[direction], 'rear power '+direction)
        for kind, _, _, name in rows:
            need(kind in enum and name == names.get(kind, ''), 'rear rail mismatch')
    modes = []
    for m, (w, h, stride, size, fits) in zip(rear['modes'], board['geometry'], strict=True):
        need((w, h) == (m['width'], m['height']) and stride == ((w*5//4+63) & ~63)
             and size == stride*h and fits == (size <= board['slot_bytes']), 'inconsistent RAW10 geometry')
        modes.append(dict(m, stride=stride, frame_bytes=size, fits_single_slot=fits))
    need(any(m['width'] == 4080 and m['height'] == 3060 and m['fits_single_slot'] for m in modes),
         'missing 4080x3060 RAW10 candidate')
    return modes


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    for key in ('fdt', 'android-probe', 'camera-ko', 'rear-module', 'front-module'):
        cli.add_argument('--'+key, type=Path, required=True)
    args = cli.parse_args()
    try:
        files = {k: path.read_bytes() for k, path in vars(args).items()}
        nodes = ROUTES['parse_fdt'](files['fdt'])[0]
        routes = [line for line in ROUTES['contract']() if line.split()[0] in ('sensor', 'camcc', 'identity', 'rail')]
        checked = ROUTES['check'](nodes, routes, files['android_probe'].decode(errors='replace'))
        need(checked['checked'] == 17 and not checked['skipped'], 'incomplete board evidence')
        enum = verify_types(camera_btf(files['camera_ko']))
        rear = read_module(files['rear_module'], True)
        front = read_module(files['front_module'], False)
        board = contract(rear['modes'])
        check_cci(nodes, board)
        modes = check_modules(board, rear, front, enum)
        result = dict(sha256={k: hashlib.sha256(v).hexdigest() for k, v in files.items()},
                      board_checks=checked['checked'], cci_source_hz=board['cci'][0],
                      rear=board['rear'], front=board['front'], slot_bytes=board['slot_bytes'],
                      identity_fields=['model', 'address_7bit', 'register', 'expected_id'],
                      power_fields=['action', 'setting', 'delay_ms'],
                      rear_power={k: [[enum[t], v, ms] for t, v, ms in rear[k]] for k in ('up', 'down')},
                      rear_modes=modes, live_sensor_readback=False, stream_verified=False)
        print(json.dumps(result, indent=2))
    except (ValueError, KeyError, IndexError, struct.error, OSError, subprocess.CalledProcessError) as exc:
        cli.error(str(exc) or 'invalid camera evidence')


if __name__ == '__main__':
    main()
