#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Small constructed descriptors and split type metadata. No firmware or device needed."""
from pathlib import Path
import runpy
import struct
import unittest
import zlib

api = runpy.run_path(str(Path(__file__).resolve().parents[2] / 'tools/probe/check-muyu-camera-module.py'))


def packed(*values):
    return struct.pack('<' + 'I' * len(values), *values)


def module(front=False, *, wrong_width=False, data_type=43, missing=False):
    data = bytearray(720)
    indices = bytearray()

    def symbol(buf):
        index = len(indices)//16 + 1
        indices.extend(packed(index, len(data), len(buf), index))
        data.extend(buf)
        return index

    def put(place, *values):
        data[place:place+4*len(values)] = packed(*values)

    model = (b'o81_aac_ov32d40_front_i' if front else b'o81_qtech_s5kjn1sq03_wide_i') + b'\0'
    put(12, len(model), symbol(model))
    put(44, 32, 2, 2, 0x300a if front else 0, 0x5632 if front else 0x38e1, 0xffff, 3)
    put(88, 1, symbol(packed(8, 1, 1)), 1, symbol(packed(8, 0, 1)))
    if not front:
        put(120, 0x34c, 0x34e, 0x340)
        put(140, 0x342)
        mode = [0] * 95
        mode[7:9] = [2, symbol(packed(1, 0, data_type, 0, 0, 4080, 3060, 10, *([0]*11)) +
                                packed(1, 0, 48, 0, 0, 512, 3056, 10, *([0]*11)))]
        mode[11:13] = [5888, 3164]
        registers = b''.join(packed(0, 0, k, 1, symbol(packed(value)), 2, 2, 0, 1, 0)
                             for k, value in [(0x34c, 4080 + wrong_width), (0x34e, 3060),
                                              (0x340, 3164), (0x342, 5888)])
        mode[29:31] = [4, symbol(registers)]
        put(0x11c, 0 if missing else symbol(packed(0, 0, 1, symbol(packed(*mode)), 0, 0)))

    b = bytearray(0xd8)
    b[:20] = b'QTI Chromatix Header'
    prefix = b'com.qti.sensormodule.'+model
    b[0x58:0x58+len(prefix)] = prefix
    struct.pack_into('<II', b, 0xa0, 0xa8, 4)
    root = struct.pack('<I32s6I', 1, b'sensorDriverData', 1, 0, 0, 0, 720, 1)
    for index, (kind, buf) in enumerate(((0, root), (3, indices), (2, b'Default\0'), (1, data))):
        struct.pack_into('<III', b, 0xa8+12*index, kind, len(b), len(buf))
        b.extend(buf)
    struct.pack_into('<II', b, 28, len(b), 5)
    return b + packed(zlib.crc32(b))


def metadata(bob=13):
    pool, records = bytearray(), bytearray()

    def name(s):
        off = 1250000 + len(pool)
        pool.extend(s.encode()+b'\0')
        return off

    def enum(label, entries):
        records.extend(packed(name(label), (6 << 24) | len(entries), 4))
        for value, member in entries:
            records.extend(packed(name(member),value))

    enum('msm_camera_power_seq_type', [(n, 'SENSOR_'+k) for n,k in
         [(0,'MCLK'), (1,'VANA'), (2,'VDIG'), (3,'VIO'), (6,'CUSTOM_REG1'),
          (7,'CUSTOM_REG2'), (8,'RESET'), (bob,'BOB')]])
    enum('i2c_freq_mode', [(n,'I2C_'+k+'_MODE') for n,k in enumerate(['STANDARD','FAST','CUSTOM','FAST_PLUS'])])
    enum('camera_sensor_i2c_type', [(n,'CAMERA_SENSOR_I2C_TYPE_'+k) for n,k in enumerate(['INVALID','BYTE','WORD','3B'])])
    return struct.pack('<HBB5I',0xeb9f,1,0,24,0,len(records),len(records),len(pool))+records+pool


class CameraModuleTests(unittest.TestCase):
    def test_descriptors(self):
        read = api['read_module']
        x, y = read(module(), True), read(module(True), False)
        self.assertEqual(x['up'], [(8,1,1)])
        self.assertEqual((x['register'],y['register']),(0,0x300a))
        self.assertEqual(x['modes'],[dict(width=4080,height=3060,csi_type=43,bits=10,other_types=[48])])
        for broken in (module()[:-4],module(wrong_width=True),module(data_type=48),module(missing=True)):
            with self.assertRaises(ValueError):
                read(broken, True)
        for offset in (28, 0xa4, 0xb8, 0xd4, 0xd8+52):
            bad=module()
            struct.pack_into('<I',bad,offset,0xffffffff)
            bad[-4:]=packed(zlib.crc32(bad[:-4]))
            with self.subTest(incorrect_offset=offset), self.assertRaises(ValueError):
                read(bad,True)

    def test_btf(self):
        self.assertEqual(api['verify_types'](metadata())[13],'SENSOR_BOB')
        for spec in (metadata(14),metadata()[:-1],metadata().replace(b'I2C_FAST_PLUS_MODE',b'I2C_PLUS_FAST_MODE')):
            with self.assertRaises(ValueError):
                api['verify_types'](spec)

    def test_rear_bus(self):
        def cells(*values):
            return struct.pack('>' + 'I' * len(values), *values)

        bus = '/soc/qcom,cci0@ac15000'
        sensor = bus+'/qcom,cam-sensor0'
        fast = bus+'/qcom,i2c_fast_plus_mode'
        board = api['contract']([])
        dt = {
            bus: {'compatible': b'qcom,cci\0', 'cell-index': cells(0), 'reg': cells(0xac15000,4096),
                  'clock-names': b'cci_0_clk_src\0cci_0_clk\0', 'clocks': cells(5,32,5,31),
                  'clock-rates': cells(37500000,0), 'gdscr-supply': cells(8),
                  'pinctrl-names': b'm0_active\0m1_active\0', 'pinctrl-1': cells(10,11)},
            sensor: {'clocks': cells(5,105), 'cci-master': cells(1), 'cam_clk-supply': cells(8),
                     'gpios': cells(9,64,0,9,14,0), 'pinctrl-names': b'cam_default\0',
                     'pinctrl-0': cells(12,13)},
            '/gdsc': {'phandle': cells(8), 'reg': cells(0xadf32bc,4),
                      'regulator-name': b'cam_cc_titan_top_gdsc\0'},
            '/gpio': {'phandle': cells(9)},
            fast: {'cci-clk-src': cells(37500000), 'hw-scl-stretch-en': cells(0), 'status': b'ok\0'},
        }
        timing = ('thigh', 'tlow', 'tsu-sto', 'tsu-sta', 'thd-dat', 'thd-sta', 'tbuf', 'trdhld', 'tsp')
        for name, value in zip(timing, (16,22,17,18,16,15,24,3,3), strict=True):
            dt[fast]['hw-'+name] = cells(value)
        for i, (pin, func) in enumerate(((72,'cci_i2c_sda1'), (73,'cci_i2c_scl1'),
                                         (64,'cam_mclk'), (14,'gpio'))):
            group = '/gpio/'+str(pin)
            dt[group] = {'phandle': cells(10+i)}
            label = f'gpio{pin}\0'.encode()
            dt[group+'/mux'] = {'pins': label, 'function': func.encode()+b'\0'}
            dt[group+'/config'] = {'pins': label, 'drive-strength': cells(2 if pin == 14 else 4),
                                   'bias-disable': b''}
        check = api['check_cci']
        check(dt, board)
        for p, field, invalid in [(bus,'clocks',cells(5,32,4,31)), (fast,'hw-thigh',cells(15)),
                                  (sensor,'cci-master',cells(0)), ('/gdsc','reg',cells(0xadf32bc,8)),
                                  ('/gpio/72/mux','function',b'cci_i2c_scl1\0'),
                                  ('/gpio/14/config','drive-strength',cells(4))]:
            changed = {**dt,p:{**dt[p],field:invalid}}
            with self.subTest(field=field), self.assertRaises(ValueError):
                check(changed,board)

    def test_board_and_slot(self):
        read=api['read_module']
        rear,front=read(module(),True),read(module(True),False)
        board=api['contract']([*rear['modes'],dict(width=8160,height=6120)])
        self.assertEqual(board['geometry'].pop(),[8160,6120,10240,62668800,False])
        enum=api['verify_types'](metadata())
        check=api['check_modules']
        with self.assertRaises(ValueError):
            check(board,rear,front,enum)  # synthetic power data is intentionally incomplete
        for key in ('up','down'):
            rear[key]=[tuple(row[:3])for row in board[key]]
        x,=check(board,rear,front,enum)
        self.assertTrue(x['fits_single_slot'])
        self.assertEqual(x['frame_bytes'],15667200)
        for k,value in [('address',16),('register',1),('expected',0xffff),('speed',1),
                        ('up',rear['up'][::-1]),('down',rear['down'][:-1])]:
            with self.subTest(field=k),self.assertRaises(ValueError):
                check(board,dict(rear,**{k:value}),front,enum)
        with self.assertRaises(ValueError):
            check(board,rear,dict(front,address=64),enum)


if __name__ == '__main__':
    unittest.main()
