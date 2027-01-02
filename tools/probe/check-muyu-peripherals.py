#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare the compiled camera/DP constants with a supplied board FDT. No hardware access."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import runpy
import struct
import subprocess
import tempfile

SOURCE = Path(__file__).resolve().parent
parse_fdt = runpy.run_path(str(SOURCE/'muyu-hw-truth-dump.py'))['parse_fdt_binary']


def words(data):
    if len(data) % 4:
        raise ValueError("invalid DT cells")
    return list(struct.unpack('>'+str(len(data)//4)+'I',data))


def strings(data):
    if not data.endswith(b'\0'):
        raise ValueError("unterminated DT string")
    return data[:-1].decode('ascii').split('\0')


def check(nodes, lines, probe=None):
    handles = {}
    for p,props in nodes.items():
        if 'phandle' not in props:
            continue
        handle, = words(props['phandle'])
        if not handle or handle in handles:
            raise ValueError('ambiguous phandle')
        handles[handle]=p

    def enabled(path):
        data=nodes[path]
        if strings(data.get('status',b'ok\0')) not in (['ok'],['okay']):
            raise ValueError(path+' not enabled')
        return data

    def lookup(suffix):
        path, = [p for p in nodes if p.endswith('/'+suffix)]
        return enabled(path), enabled(path.rsplit('/',1)[0])

    def reference(handle,compatible):
        data=enabled(handles[handle])
        if compatible not in strings(data['compatible']):
            raise ValueError('incorrect provider for '+compatible)
        return data

    def gpio(pins):
        handle,pin,flags=pins
        provider=reference(handle,'qcom,cliffs-pinctrl')
        if provider.get('gpio-controller')!=b'' or words(provider['#gpio-cells'])!=[2] or flags!=0:
            raise ValueError('unexpected GPIO provider or polarity')
        return pin

    def spi(data):
        kind,number,_=words(data['interrupts'])
        if kind!=0:
            raise ValueError('expected a GIC SPI')
        return number

    def supply(node,name):
        handle, = words(node[name+'-supply'])
        path=handles[handle]
        parent=enabled(path.rsplit('/',1)[0])
        regulator,=strings(enabled(path)['regulator-name'])
        resource,=strings(parent['qcom,resource-name'])
        return regulator,resource

    results, skipped = {}, []
    def same(key,current,expected):
        if key in results:
            raise ValueError('duplicate check '+key)
        if current != expected:
            raise ValueError(f'{key}: FDT/Android {current!r}, compiled board {expected!r}')
        results[key]=current

    dp,_=lookup('qcom,dp_display@ae154000')
    names=strings(dp['reg-names'])
    ranges=words(dp['reg'])
    if len(set(names))!=len(names) or len(ranges)!=len(names)*2:
        raise ValueError('DP region layout')
    for row in lines:
        kind,*a=row.split()
        if kind=='camcc':
            clocks=[]
            for idx in ('0','1'):
                sensor,_=lookup('qcom,cam-sensor'+idx)
                handle,_=words(sensor['clocks'])
                provider=reference(handle,'qcom,cliffs-camcc')
                if words(provider['#clock-cells'])!=[1]:
                    raise ValueError('unexpected CAM_CC clock specifier')
                clocks.append(handle)
            if clocks[0]!=clocks[1]:
                raise ValueError('different camera clock providers')
            same(kind,words(provider['reg']),list(map(int,a)))
        elif kind=='sensor':
            i=int(a[0])
            sensor,bus=lookup('qcom,cam-sensor'+a[0])
            phy_idx,=words(sensor['csiphy-sd-index'])
            phy_path,=[p for p in nodes if p.startswith('/soc/qcom,csiphy'+str(phy_idx)+'@') and p.count('/')==2]
            phy=enabled(phy_path)
            if 'qcom,csiphy' not in strings(phy['compatible']):
                raise ValueError('unexpected camera PHY')
            pins=words(sensor['gpios'])
            reset,=words(sensor['gpio-reset'])
            if len(pins)!=6 or reset!=1:
                raise ValueError('unexpected GPIO reference count')
            # Rear address is not supplied by the device tree. Keep it out
            # of the comparison unless the Android probe also matches it.
            compatible='qcom,cam-i2c-sensor' if i else 'qcom,cam-sensor'
            if compatible not in strings(sensor['compatible']):
                raise ValueError('unexpected camera bus binding')
            if i==0:
                master,=words(sensor['cci-master'])
                address=None
            else:
                if 'cci-master' in sensor:
                    raise ValueError('expected a GENI sensor')
                master=0
                address,=words(sensor['reg'])
            actual=[*words(sensor['cell-index']),words(bus['reg'])[0],spi(bus),
                    master,address,phy_idx,*words(phy['reg']),spi(phy),gpio(pins[:3]),*words(sensor['clock-rates']),
                    words(sensor['clocks'])[1],gpio(pins[3:]),*words(sensor['sensor-position-yaw']),
                    *words(sensor['sensor-position-roll']),words(sensor['aon-camera-id'])[0] if i else -1]
            wanted=list(map(int,a))
            if i==0:
                wanted[4]=None
            same('sensor'+a[0],actual,wanted)
        elif kind=='rail':
            idx,name,reg,resource,lo,hi,load=a
            sensor,_=lookup('qcom,cam-sensor'+idx)
            rails=strings(sensor['regulator-names'])
            data=[words(sensor['rgltr-'+part]) for part in ('min-voltage','max-voltage','load-current')]
            if len(set(rails))!=len(rails) or any(len(q)!=len(rails) for q in data):
                raise ValueError('ambiguous camera supply table')
            j=rails.index(name)
            levels=[q[j] for q in data]
            same('sensor'+idx+'.'+name,[*supply(sensor,name),*levels],[reg,resource,int(lo),int(hi),int(load)])
        elif kind=='identity':
            index,model,chip=a
            key='android'+index
            if probe is None:
                skipped.append(key)
                continue
            signatures=set(re.findall(r'Probe success for '+re.escape(model)+r' slot:(\d+),slave_addr:(0x[\da-fA-F]+),sensor_id:(0x[\da-fA-F]+)',probe))
            entry,=signatures
            slot,address,value=[int(q,0) for q in entry]
            board=next(l.split() for l in lines if l.startswith('sensor '+index+' '))
            # Rear CCI logs the 8-bit address; front GENI logs the 7-bit address.
            same(key,[slot,address,value],[int(index),int(board[5])*(2 if int(index)==0 else 1),int(chip)])
        elif kind=='range':
            j=names.index(a[0])*2
            same(a[0],ranges[j:j+2],list(map(int,a[1:])))
        elif kind=='switch':
            switch,bus=lookup('wcd939x_i2c@e')
            address,=words(switch['reg'])
            same('wcd939x',[words(bus['reg'])[0],spi(bus),address,
                           gpio(words(switch['reset-gpios'])),supply(switch,'vdd-usb-cp')[0]],[*map(int,a[:-1]),a[-1]])
        elif kind=='dp':
            same('dp.max_khz',[words(dp['qcom,max-'+clock+'-frequency-khz'])[0] for clock in ('pclk','lclk')],list(map(int,a)))
        else:
            raise ValueError('unknown expected row')
    return dict(checked=len(results),values=results,skipped=skipped,live_sensor_readback=False,
                display_sink_verified=False,stream_verified=False)


def contract():
    with tempfile.TemporaryDirectory() as d:
        exe=Path(d)/'board'
        subprocess.run(['c++','-std=c++20','-Wall','-Wextra','-Werror',SOURCE/'muyu-port-routes.cpp','-o',exe],check=True)
        return subprocess.check_output([exe],text=True).splitlines()


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('fdt',type=Path)
    p.add_argument('--android-probe',type=Path)
    args=p.parse_args()
    try:
        data=args.fdt.read_bytes()
        probe=args.android_probe.read_text(errors='replace') if args.android_probe else None
        out=check(parse_fdt(data)[0],contract(),probe)
        out['fdt_sha256']=hashlib.sha256(data).hexdigest()
        print(json.dumps(out,indent=2))
    except (KeyError,ValueError,IndexError,StopIteration,struct.error,OSError) as exc:
        p.error(str(exc) or 'missing unique hardware route')


if __name__=='__main__':main()
