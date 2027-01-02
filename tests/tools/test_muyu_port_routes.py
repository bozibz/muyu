#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Reject an invalid provider even when the GPIO, clock or IRQ number still matches."""
from copy import deepcopy
from pathlib import Path
import runpy
import struct

probe = Path(__file__).resolve().parents[2] / 'tools/probe/check-muyu-peripherals.py'
check = runpy.run_path(str(probe))['check']


def words(*values):
    return struct.pack('>'+str(len(values))+'I', *values)


def strings(*values):
    return b''.join(v.encode('ascii')+b'\0' for v in values)


rear_bus = '/soc/qcom,cci0@ac15000'
front_bus = '/soc/i2c@880000'
rear, front = rear_bus+'/qcom,cam-sensor0', front_bus+'/qcom,cam-sensor1'
clk, pins = '/soc/camcc', '/soc/gpio'
phy1, phy4 = '/soc/qcom,csiphy1@1', '/soc/qcom,csiphy4@4'
switch = '/soc/i2c@a80000/wcd939x_i2c@e'
dt = {
    '/soc': {},
    '/soc/qcom,dp_display@ae154000': {'reg-names': strings('dp_aux'), 'reg': words(512, 192)},
    rear_bus: {'interrupts': words(0, 426, 1), 'reg': words(100, 4096)},
    front_bus: {'interrupts': words(0, 373, 4), 'reg': words(200, 4096)},
    '/soc/i2c@a80000': {'interrupts': words(0, 353, 4), 'reg': words(300, 4096)},
    switch: {'reg': words(14), 'reset-gpios': words(3, 119, 0), 'vdd-usb-cp-supply': words(4)},
    clk: {'reg': words(16, 64), 'phandle': words(2), 'compatible': strings('qcom,cliffs-camcc', 'syscon'),
          '#clock-cells': words(1)},
    pins: {'phandle': words(3), 'compatible': strings('qcom,cliffs-pinctrl'),
           'gpio-controller': b'', '#gpio-cells': words(2)},
    '/soc/rail': {'qcom,resource-name': strings('ldox')},
    '/soc/rail/v': {'phandle': words(4), 'regulator-name': strings('pmic_v')},
    phy1: {'reg': words(1000, 8192), 'interrupts': words(0, 478, 1), 'compatible': strings('qcom,csiphy')},
    phy4: {'reg': words(2000, 8192), 'interrupts': words(0, 122, 1), 'compatible': strings('qcom,csiphy')},
}
for i, path in enumerate((rear, front)):
    dt[path] = {
        'compatible': strings('qcom,cam-i2c-sensor' if i else 'qcom,cam-sensor'),
        'cell-index': words(i), 'csiphy-sd-index': words(1 if not i else 4), 'clock-rates': words(19200000),
        'clocks': words(2, 105 + 8*i), 'gpios': words(3, 64+4*i, 0, 3, 14-11*i, 0), 'gpio-reset': words(1),
        'sensor-position-yaw': words(180-180*i), 'sensor-position-roll': words(90+180*i),
        'regulator-names': strings('cam_vana', 'cam_clk'), 'rgltr-min-voltage': words(2800000, 0),
        'rgltr-max-voltage': words(2800000, 0), 'rgltr-load-current': words(90000, 0),
        'cam_vana-supply': words(4),
    }
dt[rear]['cci-master'] = words(1)
dt[front].update({'reg': words(32), 'aon-camera-id': words(0)})
lines = [
    'camcc 16 64',
    'sensor 0 100 426 1 16 1 1000 8192 478 64 19200000 105 14 180 90 -1',
    'sensor 1 200 373 0 32 4 2000 8192 122 68 19200000 113 3 0 270 0',
    'rail 0 cam_vana pmic_v ldox 2800000 2800000 90000',
    'identity 0 rear 14561', 'identity 1 front 22066',
    'switch 300 353 14 119 pmic_v', 'range dp_aux 512 192',
]
android = ('Probe success for rear slot:0,slave_addr:0x20,sensor_id:0x38e1\n'
           'Probe success for front slot:1,slave_addr:0x20,sensor_id:0x5632\n')
valid = check(dt, lines, android)
assert valid['checked'] == len(lines) and not valid['skipped']
assert not any(valid[k] for k in ('live_sensor_readback','display_sink_verified','stream_verified'))
assert check(dt, lines)['skipped'] == ['android0','android1']


def reject(tree, sample=android):
    try:
        check(tree, lines, sample)
    except (ValueError, KeyError):
        return
    raise AssertionError('a contradictory board route was accepted')


faults = [
    (rear, 'compatible', strings('qcom,cam-i2c-sensor')),
    (clk, 'status', strings('disabled')), (rear_bus, 'status', strings('disabled')),
    (clk, 'compatible', strings('qcom,cliffs-pinctrl')), (clk, '#clock-cells', words(2)),
    (clk, 'reg', words(17, 64)), (front, 'clocks', words(3, 113)), (front, 'clocks', words(2, 113, 1)),
    (pins, '#gpio-cells', words(1)), (pins, 'gpio-controller', words(1)),
    (rear, 'gpios', words(3, 64, 0, 2, 14, 0)), (switch, 'reset-gpios', words(3, 119, 1)),
    (rear_bus, 'interrupts', words(1, 426, 1)), (phy4, 'interrupts', words(1, 122, 1)),
    (phy1, 'compatible', strings('qcom,other')), (front, 'cci-master', words(0)),
    (rear, 'regulator-names', strings('cam_vana', 'cam_vana')), (rear, 'rgltr-load-current', words(90000)),
    ('/soc/rail/v', 'status', strings('disabled')), ('/soc/rail', 'status', strings('disabled')),
]
for path,key,value in faults:
    fixture = deepcopy(dt)
    fixture[path][key] = value
    reject(fixture)
reject({**dt, '/soc/qcom,csiphy1@dead': dt[phy1]})
reject({**dt, '/soc/alias': dt[clk]})
reject(dt, android.replace('0x38e1', '0x38e2'))
reject(dt, android.replace('0x20', '0x10'))
print('Board wiring, phandle providers, bus type and rejected routes passed')
