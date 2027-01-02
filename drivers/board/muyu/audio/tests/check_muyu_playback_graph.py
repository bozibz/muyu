#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Inspect the MUYU playback graphs and independent speaker presets, without DSP I/O.

The ACDB FourCC layout can also be seen in UniXNU-sheng's
scripts/sheng_stock_audio.py. This reader selects MUYU's own graph keys only.
It emits scalar facts, not an APM command stream or reusable vendor blobs.
"""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import stat
import struct
import sys
import xml.etree.ElementTree as ET

from muyu_acdb import (aliases, calibration_rows, dependency_chain, get, graph_entries, modules,
                       sections, tagged, u32, unkeyed, vec)

PINS = {
    "acdb": "2bcae6eeab2edb2b59f641ec4bfe7409cb33ad63ffb57b27e3da121c657fb2cf",
    "kv": "b6f5610d1f5d572f6428dc4969a5dcdcd0f6a4469d0115da9c4d7c19bae0b556",
    "game": "ba8988f827ac3bfa951dc11094a7e4e031c940be34c07cf4dd9cf66058402e7b",
    "sva": "0e895c95f74a618a047f8dd1b0ca2fd9f00196836cc33b4d7e314f7d263d5606",
    "video": "c2d48426e906190d81e958b36ed6032043f09ee5ba807dbd50328eb73988984a",
    "powersave": "4f23837f02f16eabfc72b2c14b0ec785dab7e411168013ebbf218028b16ef159",
    "sa": "8b5bfc06cbff5c5f7df047524db0d6040c9fc80232d4af6f5ae242ef0efc83f5",
}
STREAMS = {"deep": 0xa1000001, "low": 0xa100000e}
EFFECTS = {"mbdrc": 0xac000002, "mspp": 0xac00000b}


def require(value):
    if not value:
        raise ValueError("invalid structure")


def load(path, kind):
    s = path.lstat()
    require(stat.S_ISREG(s.st_mode) and 0 < s.st_size <= (4 << 20))
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as stream:
        require(os.path.samestat(s, os.fstat(fd)))
        data = stream.read(s.st_size+1)
        end = os.fstat(fd)
    require(s.st_size == len(data) == end.st_size and s.st_mtime_ns == end.st_mtime_ns)
    require(hashlib.sha256(data).hexdigest() == PINS[kind])
    return data


def resolve_graphs(parts):
    keep = {}
    for name, stream in STREAMS.items():
        for suffix, pp in EFFECTS.items():
            keys = ((0xa1000000,stream),(0xa2000000,0xa2000001),(0xab000000,1),(0xac000000,pp))
            keep[tuple(sorted(keys))] = name+"_"+suffix
    result, total = {}, 0
    for key, deps in graph_entries(parts):
        total += 1
        name = keep.get(tuple(sorted(key.items())))
        if name is None:
            continue
        path = dependency_chain(parts, deps)
        require(len(path) == 4 and name not in result and path[0] == 0xb0000002)
        result[name] = path
    require(len(result) == 4)
    return total, result


def channel_masks(parts, owner):
    rows = tagged(parts, owner, 0xb0000002, 0xc0000004, 0xa9000000)
    require(set(rows) == {1, 2, 3, 4})
    masks = []
    for channel in sorted(rows):
        body = rows[channel][0x0700100e, 0x4433, 0x0800101b]
        values = struct.unpack("<IIHHI6H", body)
        mask = (1 << channel) - 1
        require(values == (3, 0, 1, 1, mask, 4, 32, 0, 0, 1, 0))
        masks.append(mask)
    return masks


def stream_levels(parts, owner):
    # Only this stream has the keyed 16-step table. Do not turn these
    # entries into a second gain on top of the policy engine and fader.
    selected = {0xb0000001, 0xb0000023}
    entries = {}
    for sg, (key,), table in calibration_rows(parts, owner, selected, (0xa4000000,)):
        require(sg == 0xb0000001 and key not in entries)
        item = table[0x0700101b, 0x401f, 0x08001038]
        chan, group, reserved, level = struct.unpack("<4I", item)
        require((chan, group, reserved) == (1, 0x7e, 0))
        flag, = struct.unpack("<I", table[0x0700101b, 0x401f, 0x08001036])
        require(flag == int(key == 15) and level)
        entries[key] = level
    require(sorted(entries) == list(range(16)) and entries[0] == 1 << 28)
    curve = [round(20 * math.log10(entries[i] / entries[0]), 5) for i in range(16)]
    require(all(abs(value + i * 3) < .001 for i, value in enumerate(curve)))
    return dict(instance="401f", key="a4000000", pid="08001038", rows=16,
                levels_relative_db=curve, other_flag_at=15, low_latency_rows=0)


def playback(data):
    parts=sections(data)
    count, routes=resolve_graphs(parts)
    owner=modules(parts)
    active={sg for path in routes.values() for sg in path}
    blocks=unkeyed(parts,owner,active)
    speaker=blocks[0xb0000002]
    # Distinguish the device-side amplifier calibration from stream effects.
    tdm,body=get(speaker,0x0700100e,0x08001017)
    require(len(body)==12 and struct.unpack("<IHHI",body)==(48000,32,4,1))
    require(vec(get(speaker,0x0700100e,0x0800113c)[1],0,4) == (0,0,4,0))
    require(u32(get(speaker,0x0700100e,0x0800106a)[1],0) == 2)
    amp,body=get(speaker,0x10013d01,0x10013d12)
    require(len(body)==15584 and bytes(body[4:10])==b"SKTune")
    amp_flag=u32(get(speaker,0x10013d01,0x10013d11)[1],0)
    details={}
    shared={}
    for name,route in routes.items():
        default=blocks[route[1]]
        entry={"dependency_order":[f"{sg:08x}" for sg in route]}
        if name.endswith("mspp"):
            inst,payload=get(default,0x070010de,0x0800137b)
            require(len(payload)==50612 and u32(payload,0)==len(payload)-4)
            entry.update(mspp_instance=inst,mspp_bytes=len(payload))
        else:
            mid=0x100108db
            inst,flag=get(default,mid,0x10904)
            require(len(flag)==4 and u32(flag,0)==int(name.startswith("deep")))
            bands=struct.unpack("<102i",get(default,mid,0x108ec)[1])
            deep=name.startswith("deep")
            require(bands[:2]==(20,2 if deep else 4) and bool(any(bands[22:]))!=deep)
            require(all(bands[22+20*i:42+20*i]==bands[22:42] for i in range(1,4)))
            limits=get(default,mid,0x108f5)[1]
            require(len(limits)==324 and u32(limits,0)==20)
            require(vec(limits,4,20)==bands[2:22])
            bass=get(default,mid,0x1075b)[1]
            require(len(bass)==320)
            mi=0x10014000
            other,param=get(default,mi,0x10014002)
            require(len(param)==144)
            group=struct.unpack("<36f",param)
            require(all(math.isfinite(x) for x in group) and group[0]==5)
            rows=[list(map(lambda x:round(x,5),group[1+7*i:8+7*i])) for i in range(5)]
            require([row[0] for row in rows]==[300,1000,4700,9000,0])
            eq=get(default,mi,0x10014003)[1]
            require(len(eq)==704)
            records=[list(map(lambda x:round(x,5),r)) for r in struct.iter_unpack("<11f",eq)]
            require(len(records)==16 and all(math.isfinite(x) for r in records for x in r))
            for k,body in [("control_a",param),("control_b",eq)]:
                h=hashlib.sha256(body).hexdigest()
                require(shared.setdefault(k,h)==h)
            entry.update(dap_instance=inst,dap_initial_flag=u32(flag,0),optimizer_channels=bands[1], optimizer_raw=bands[22:42],
                         regulator_bands=20,bass_control_words=len(bass)//4,
                         adjacent_instance=other,adjacent_initial_flag=u32(get(default,mi,0x10014001)[1],0),
                         five_band_raw=rows,eq_records=len(records),
                         first_two_records=records[:2])
        details[name]=entry
    return {"chunks":len(parts),"graph_rows":count,"module_instances":len(owner),
            "selected_subgraphs":len(active),"tdm_masks":channel_masks(parts,owner),
            "deep_gain":stream_levels(parts,owner),"tdm_instance":tdm,"tdm_rate":48000,"tdm_width":32,"tdm_channels":4,
            "amp_instance":amp,"amp_initial_flag":amp_flag,"sktune_bytes":15584,"routes":details}


def policy(data):
    root=ET.fromstring(data)
    def match(rows,expected):
        require(len(rows)==1)
        actual=[(int(g.get("key"),16),int(g.get("value"),16)) for g in rows[0].findall("graph_kv")]
        require(len(actual)==len(expected) and dict(actual)==expected)
    for stream,name in [("deep","PAL_STREAM_DEEP_BUFFER"),("low","PAL_STREAM_LOW_LATENCY")]:
        items=root.findall(f".//stream[@type='{name}']/keys_and_values")
        match([x for x in items if x.get("Direction")=="RX" and x.get("Instance")=="1"],
              {0xa1000000:STREAMS[stream],0xab000000:1})
        for effect,config in [("mbdrc",None),("mspp","mspp")]:
            rows=root.findall(".//devicepp[@id='PAL_DEVICE_OUT_SPEAKER']/keys_and_values")
            match([x for x in rows if x.get("CustomConfig")==config and name in x.get("StreamType","").split(",")],
                  {0xa2000000:0xa2000001,0xac000000:EFFECTS[effect]})
    return {"selector_pairs":4,"instance":1}


def scene(data):
    require(len(data)==2488 and data[:4]==b"SPKD" and u32(data,4)==0x920 and
            data[8:12]==b"NUMM" and u32(data,12)==5 and data[0x924:0x92c]==b"ENDSEND0")
    at=16
    fields=[]
    for name in (b"OAL1",b"NORM",b"MOVI",b"GAME",b"OAL2"):
        n=u32(data,at+4)
        require(data[at:at+4]==name and n==(2092 if not fields else 48))
        require(data[at+8:at+16]==b"MODUAMP0" and data[at+8+n-4:at+8+n]==b"ENDM")
        tag,channel,index,value=struct.unpack_from("<4siif",data,at+32)
        require(tag==b"AMP0" and (channel,index)==(-1,0) and math.isfinite(value))
        fields.append(value)
        at+=n+8
    require(at==0x924 and data[0x44:0x4c]==b"MODUPEQ0" and data[0x83c:0x844]==b"EMODENDM")
    values=[]
    for i in range(127):
        tag,channel,index,value=struct.unpack_from("<4siif",data,0x4c+16*i)
        require(tag==b"PEQ0" and channel==-1 and index==i-1 and math.isfinite(value))
        values.append(round(value,4))
    require(values[0]==1)
    groups=[values[1+7*i:8+7*i] for i in range(18)]
    require(all(row==[2,1,0,500,1,0,1] for row in groups[3:]))
    return {"oal1_amp_raw":fields[0],"peq_rows":len(groups),"first_three_raw":groups[:3]}


def stereo_asset(data):
    require(len(data)==2228 and data[:4]==b"MODL" and data[40:44]==b"NCH0" and u32(data,44)==2)
    require(data[48:52]==b"LEN0" and u32(data,52)==256 and data[56:60]==b"FIR0")
    require(data[0x83c:0x840]==b"PGAN" and data[0x844:0x848]==b"NSOS" and u32(data,0x848)==4)
    require(data[0x84c:0x850]==b"COEF" and data[-4:]==b"ENDM")
    gain=struct.unpack_from('<f',data,0x840)[0]
    require(0 < gain < 4 and all(math.isfinite(x) for x, in struct.iter_unpack('<f',data[60:0x83c])))
    return {"fir_channels":2,"fir_length":256,"sos":4,"pregain_raw":round(gain,6)}

def self_test():
    def reject(fn,*args):
        try:
            fn(*args)
        except (KeyError,IndexError,ValueError,struct.error,ET.ParseError):
            return
        raise ValueError("bad case accepted")
    def pack(*v):
        return struct.pack("<"+"I"*len(v),*v)
    def envelope(records):
        data=b"".join(tag+pack(len(body))+body for tag,body in records)
        return b"ACDB"+pack(0,len(data))+data
    indices=[0xb0000002,4,9,16]
    path=pack(4,indices[0],0,4,1,indices[0],9,1,4,16,1,9)
    keys=pack(1,4,1,0xa1000000,0xa2000000,0xab000000,0xac000000,0)
    lut=pack(4,4)
    for stream in STREAMS.values():
        for effect in EFFECTS.values():
            lut+=pack(stream,0xa2000001,1,effect,0,0)
    records=[(b"GKVT",keys),(b"GKVL",lut),(b"POOL",pack(len(path))+path)]
    p=sections(envelope(records))
    n,graphs=resolve_graphs(p)
    require(n==4 and all(val==indices for val in graphs.values()))
    reject(sections,envelope(records)[:-1])
    reject(sections,envelope(records+records))
    reject(sections,b"ACDB"+pack(0,8)+b"POOL"+pack(0xffffffff))
    reject(resolve_graphs,dict(p,GKVL=lut[:-4]))
    reject(resolve_graphs,dict(p,POOL=pack(4,1)))
    reject(resolve_graphs,dict(p,GKVT=keys[:-4]+pack(0xfffe)))
    reject(resolve_graphs,dict(p,GKVL=lut[:-24]+lut[8:32]))
    p=dict(SGIT=pack(1,1,1,16,2,1,9,42),CSLU=pack(1,1,1,0,0),CAKT=pack(0),
           CDLU=pack(0,1,0,0,0),CDDE=pack(1,42,10),CDDO=pack(1,0),POOL=pack(4,0))
    own=modules(p)
    require(unkeyed(p,own,{1})[1][9,42,10]==pack(0))
    for name,broken in (("CDLU",pack(1,1,0,0,0)),("CDLU",pack(0,2,0,0,0)),
                        ("CDDE",pack(1,41,10)),("CDDO",pack(1,0xfffffffe)),("CDDO",pack(2,0)),
                        ("CSLU",pack(1,1,0))):
        reject(unkeyed,dict(p,**{name:broken}),own,{1})
    # Keyed rows and tags have independent lookup and offset formats.
    keyed=dict(p,CAKT=pack(1,11),CDLU=pack(1,2,0,0,0,0,1,0,0,0))
    require([k for _,k,_ in calibration_rows(keyed,own,{1},(11,))]==[(0,),(1,)])
    reject(unkeyed,keyed,own,{1})
    t=dict(p,MTKL=pack(1,17,0),TMLU=pack(1,1,17,0),TMDE=pack(1,9,42),
           MTKT=pack(1,1,17,0),MTLU=pack(1,2,0,0,0,1,0,8),MTDE=pack(1,42,10),
           MTDO=pack(1,12,1,20),POOL=pack(8,1,55,4,0,4,3))
    modes=tagged(t,own,1,17,55)
    require(len(modes)==2 and modes[1][9,42,10]==pack(3))
    for name,broken in (("MTKL",pack(1,17,20)),("MTDE",pack(1,41,10)),
                        ("TMDE",pack(1,10,42)),("MTLU",pack(1,2,0,0,0,0,0,8)),
                        ("MTDO",pack(1,12,1,25)),("TMLU",pack(2,1,17,0,1,17,0))):
        reject(tagged,dict(t,**{name:broken}),own,1,17,55)
    names=dict(GALS=pack(1,1,1,33,55,0),POOL=pack(8,4)+b"name")
    require(list(aliases(names))==[(((33,55),),b"name")])
    reject(lambda: list(aliases(dict(names,POOL=pack(8,5)+b"name"))))
    reject(scene,bytes(2488))
    reject(stereo_asset,bytes(2228))
    return "passed"


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--self-test",action="store_true")
    ap.add_argument("--acdb",type=Path)
    ap.add_argument("--kv",type=Path)
    ap.add_argument("--profiles",type=Path,help="directory with the seven stock MiSound speaker assets")
    options=ap.parse_args()
    if not any(vars(options).values()):
        ap.error("provide a local input or --self-test")
    result={"live_verified":False}
    try:
        if options.self_test:
            result["synthetic"]=self_test()
        if options.acdb:
            result["playback"]=playback(load(options.acdb,"acdb"))
        if options.kv:
            result["selectors"]=policy(load(options.kv,"kv"))
        if options.profiles:
            root=options.profiles
            require(stat.S_ISDIR(root.lstat().st_mode))
            result["stereo_asset"]=stereo_asset(load(root/"misoundsa_spk_config.bin","sa"))
            scenes={}
            for mode in ("game","video","sva"):
                for suffix in ("","_powersave"):
                    key=mode+suffix
                    data=load(root/f"misound_res_spk_power_{key}.bin","powersave" if suffix else mode)
                    scenes[key]=scene(data)
            result["scenes"]=scenes
    except (OSError,KeyError,AttributeError,IndexError,ValueError,TypeError,struct.error,ET.ParseError):
        print('{"error":"playback_inputs_rejected"}',file=sys.stderr)
        return 1
    print(json.dumps(result,sort_keys=True,allow_nan=False))
    return 0


if __name__=="__main__":
    sys.exit(main())
