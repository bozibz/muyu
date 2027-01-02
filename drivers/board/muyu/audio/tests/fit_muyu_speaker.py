#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Generate/check the opt-in O81 biquads from an explicitly supplied speaker table.

This is a local attenuation-only approximation. No renderer implementation or
hardware constants are inferred from an unlabelled vendor gain unit.
"""
import argparse
import cmath
import hashlib
import json
import math
import os
from pathlib import Path
import re
import stat
import sys
from xml.etree import ElementTree as ET

RATE = 48000
SCALE = 1 << 27
CENTERS = (47,141,234,328,469,656,844,1031,1313,1688,2250,3000,3750,4688,5813,7125,9000,11250,13875,19688)
CHANNELS = ("gain_left", "gain_right", "gain_left_surround", "gain_right_surround")
HEADROOM = round(32768 * 10**(-0.25/20))


def require(condition, message):
    if not condition:
        raise ValueError(message)


def coefficients(index, f, q, level):
    """Integer Hz, Q in hundredths, gain in sixteenths of a dB for our design."""
    omega = 2 * math.pi * f / RATE
    c = math.cos(omega)
    alpha = math.sin(omega) / (2 * (q/100))
    if index == 0:
        values = ((1+c)/2, -1-c, (1+c)/2, 2*c, alpha-1)
        denominator = 1+alpha
    else:
        a = 10**(level/(16*40))
        values = (1+alpha*a, -2*c, 1-alpha*a, 2*c, alpha/a-1)
        denominator = 1+alpha/a
    out = tuple(round(v*SCALE/denominator) for v in values)
    if not index:
        out = (out[0],-2*out[0],out[0],out[3],out[4])
    require(max(abs(x) for x in out)<2*SCALE, "coefficient range")
    require(abs(out[4]) < SCALE and SCALE-out[4] > abs(out[3]), "unstable section")
    return out


def response(section, z):
    b0,b1,b2,a1,a2=section
    numerator = abs(b0+z*(b1+z*b2))
    denominator=abs(SCALE-z*(a1+z*a2))
    return 20*math.log10(max(numerator/denominator,1e-14))


def target(raw):
    # Conservative internal design rule, not a claim that the proprietary
    # unit is 1/32 dB. No positive target or inferred channel-dependent gain.
    return max(-10.0, min(0.0,raw/32))


def fit(levels):
    require(len(levels)==len(CENTERS), "target length")
    samples=[]
    for i,f in enumerate(CENTERS):
        left=target(levels[i])
        samples.append((float(f),left,4))
        if i+1<len(CENTERS):
            right=target(levels[i+1])
            for t in (0.25,0.5,0.75):
                samples.append((f*(CENTERS[i+1]/f)**t,left+(right-left)*t,1))
    points=[cmath.exp(-2j*math.pi*x/RATE) for x,_,_ in samples]
    def curve(k,design):
        section=coefficients(k,*design)
        return [response(section,z) for z in points]
    design=[[77,70,0],[469,140,-54],[844,240,-45],[1750,130,-6],
            [2400,180,-28],[3600,180,-76],[4640,300,-24]]
    limits=[(54,101),(350,580),(660,1010),(1230,1930),(2010,2880),(3100,4100),(4240,5220)]
    terms=[curve(k,s) for k,s in enumerate(design)]
    for step in ((32,40,12),(16,20,6),(8,10,3),(4,5,2),(1,1,1)):
        for _ in range(24):
            moved=False
            for k in range(len(design)):
                others=[sum(v for j,v in enumerate(vs) if j!=k)-s[1] for s,vs in zip(samples,zip(*terms))]
                def loss(values):
                    return sum(w*(r+v)**2 for r,v,(_,_,w) in zip(others,values,samples))
                best=loss(terms[k])
                for col in range(3 if k else 1):
                    for direction in (-1,1):
                        trial=design[k].copy()
                        trial[col]+=step[col]*direction
                        if not (limits[k][0]<=trial[0]<=limits[k][1] and 40<=trial[1]<=500 and -128<=trial[2]<=0):
                            continue
                        values=curve(k,trial)
                        error=loss(values)
                        if error < best - 1e-9:
                            best,terms[k],design[k]=error,values,trial
                            moved=True
            if not moved:
                break
    sections=[coefficients(k,*v) for k,v in enumerate(design)]
    result=measure(levels,sections)
    return design,sections,result


def measure(levels,sections):
    def value(f):
        z=cmath.exp(-2j*math.pi*f/RATE)
        return sum(response(row,z) for row in sections)
    values=[value(f) for f in CENTERS]
    errors=[x-target(y) for x,y in zip(values,levels)]
    peak=max(value(hz) for hz in range(1,24001))
    return dict(rms_error_db=round(math.sqrt(sum(x*x for x in errors)/len(errors)),6),
                max_error_db=round(max(map(abs,errors)),6), peak_db=round(peak+20*math.log10(HEADROOM/32768),6),
                hz=list(CENTERS),target_db=[target(g) for g in levels],
                fitted_db=[round(x,4) for x in values])

# A compact recipe suffices for a clean checkout without the original XML.
DESIGN = [[79,70,0],[447,161,-60],[804,239,-45],[1930,500,-3],
          [2608,248,-41],[3659,334,-84],[4500,500,-39]]
PIN = "30d680b285cee0a6807ec5f1c4e2f5f7fa0f91b9b5e1467a11953b3e94752325"
VENDOR_PIN = "7c1c8e15a20214761f21f6c339ab3c9990566443de3864cf341ca1ace8d9543f"


def read(path):
    s = path.lstat()
    require(stat.S_ISREG(s.st_mode) and 0 < s.st_size <= 2 << 20, "input")
    fd = os.open(path,os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
    with os.fdopen(fd,"rb") as f:
        before = os.fstat(fd)
        require(os.path.samestat(s,before) and stat.S_ISREG(before.st_mode), "changed")
        data=f.read(s.st_size+1)
        after=os.fstat(fd)
    require(len(data)==s.st_size==after.st_size and s.st_mtime_ns==after.st_mtime_ns, "changed")
    return data


def parse(body):
    require(b"<!DOCTYPE" not in body.upper() and b"<!ENTITY" not in body.upper(), "unsupported XML")
    r=ET.fromstring(body)
    matches=r.findall("./tuning[@name='speaker']")
    require(len(matches)==1, "endpoint")
    t=matches[0]
    require(t.get("endpoint_type")=="speaker" and t.get("tuned_rate")=="48000" and
            t.get("output_channels")=="4" and t.get("mono_device")=="false", "format")
    sections=t.findall("data")
    require(len(sections)==1, "section")
    data=sections[0]
    require(len(data.findall("audio-optimizer-bands"))==1, "band group")
    bands=data.findall("audio-optimizer-bands/band_optimizer")
    require(tuple(int(n.attrib["frequency"]) for n in bands)==CENTERS, "frequency grid")
    levels=[]
    for n in bands:
        v=[int(n.attrib[ch]) for ch in CHANNELS]
        require(all(x==v[0] for x in v) and -1024<=v[0]<=1024, "different channels")
        levels.append(v[0])
    return levels,data


def verify_header(body,sections):
    text=body.decode("utf-8")
    raw=re.findall(r'kO81SpeakerStages\s*\[kSpeakerEqStages\]\s*=\s*\{(.*?)\};',text,re.S)
    require(len(raw)==1, "profile table")
    rows=re.findall(r'\{([^{}]+)\}',raw[0])
    values=[tuple(map(int,row.split(','))) for row in rows]
    headroom=re.findall(r'kO81PreGainQ15\s*=\s*(\d+)',text)
    require(values==sections and headroom==[str(HEADROOM)], "profile drift")


def facts(t):
    regulator=t.findall("regulator-tuning/band_regulator")
    require([int(v.get('frequency')) for v in regulator]==list(CENTERS), "regulator grid")
    entries=[]
    for n in regulator:
        lo,hi=int(n.get('threshold_low')),int(n.get('threshold_high'))
        require(lo<hi and n.get("isolated_band") in ("true","false"), "regulator row")
        if n.get("isolated_band")=="true":
            entries.append([int(n.get("frequency")),lo,hi])
    def values(node):
        return [int(x) for x in node.attrib['value'].split(',')]
    raw=values(t.find('bass-mbdrc-tuning'))
    require(len(raw)==80, "bass dynamics shape")
    stress=values(t.find('regulator-stress-amount'))
    require(stress==[136]*4, "stress")
    mix={}
    for node in t.findall('output-mode/mix_matrix/element'):
        mode,count,*row=values(node)
        require(count==len(row) and mode not in mix, "mix matrix")
        mix[mode]=row
    require(len(mix)==8 and mix[0]==[8192]*4 and mix[1]==[16384,0]*2+[0,16384]*2, "speaker mix")
    sibilance=[values(t.find("regulator-sibilance-suppress-amounts-"+suffix))
               for suffix in ("left","right","left-surround","right-surround")]
    require(len(sibilance[0])==6 and sibilance==[sibilance[0]]*4, "sibilance")
    flags=["regulator-enable","audio-optimizer-enable","bass-mbdrc-enable",
           "volume-leveler-compressor-enable","bass-extraction-enable","regulator-speaker-dist-enable"]
    return dict(isolated_bands_raw=entries,bass_control_words=len(raw),
                bass_groups_of_ten=[raw[i:i+10] for i in range(0,len(raw),10)],
                sibilance_raw=sibilance[0],stress_raw=stress,mode_1_matrix_raw=mix[1],
                virtual_bass_compressor_raw=values(t.find("virtual-bass-compressor-tuning")),
                flags={f:t.find(f).attrib['value']=="true" for f in flags})


def endpoints(body, vendor):
    root=ET.fromstring(body)
    rows=root.findall("./tuning[@endpoint_type='speaker']")
    endpoints={row.get("name"):int(row.get('output_channels')) for row in rows}
    require(len(rows)==len(endpoints), "speaker names")
    if vendor:
        require(endpoints.get("speaker_landscape")==endpoints.get("speaker_portrait")==2,
                "vendor landscape/portrait")
        return endpoints
    speaker=root.find("./tuning[@name='speaker']")
    require(speaker.find("device_id[@id='default_internal_speaker']").get("endpoint_port")
            =="internal_speaker", "internal endpoint")
    keys=("ieq-enable","volume-leveler-enable","dialog-enhancer-enable","surround-decoder-enable",
          "graphic-equalizer-enable","bass-enhancer-enable","virtual-bass-process-enable","virtualizer-enable")
    profiles={}
    for profile in root.findall("profile"):
        e=profile.find("data/endpoint_type[@id='speaker']")
        preset=e.find("include").get("ieq_preset")
        p=root.find(f"./preset[@type='ieq'][@id='{preset}']")
        require(tuple(int(n.get("frequency")) for n in p.findall('data/ieq-bands/band_ieq'))==CENTERS,
                "profile grid")
        require(all(e.find(key).get("value") in ("true","false") for key in keys), "profile switch")
        row={key:e.find(key).get("value")=="true" for key in keys}
        row.update(ieq_preset=p.get("name"),ieq_amount=int(e.find("ieq-amount").get("value")),
                   peak_raw=int(e.find("peak-value").get("value")))
        profiles[profile.get("name")]=row
    require(len(profiles)==9 and profiles["Music"]["ieq_preset"]=="balanced" and
            profiles["Music"]["ieq-enable"] and profiles["Music"]["virtual-bass-process-enable"] and
            not profiles["Music"]["bass-enhancer-enable"],
            "music")
    return dict(outputs=endpoints,profiles=profiles,live_verified=False)


def self_test():
    r=ET.Element('device_data')
    t=ET.SubElement(r,'tuning',name='speaker',mono_device='false',output_channels='4',
                    tuned_rate='48000',endpoint_type='speaker')
    bands=ET.SubElement(ET.SubElement(t,'data'),'audio-optimizer-bands')
    for i,f in enumerate(CENTERS):
        ET.SubElement(bands,'band_optimizer', frequency=str(f),**{c:str(i-5) for c in CHANNELS})
    require(parse(ET.tostring(r))[0]==list(range(-5,15)), "synthetic channels")
    for field in ('gain_right','frequency','gain_left_surround'):
        bands[0].set(field,'99')
        try:
            parse(ET.tostring(r))
        except ValueError:
            pass
        else:
            raise ValueError("negative case")
        bands[0].set(field,'47' if field=='frequency' else '-5')
    require(target(128)==0 and target(-1024)==-10 and target(-32)==-1, "gain cap")
    return "passed"


def main():
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--header',type=Path)
    ap.add_argument('--tuning',type=Path,help="O81 /odm/etc/dolby/dax-default.xml")
    ap.add_argument('--vendor',type=Path,help="optional two-channel vendor XML, audit only")
    ap.add_argument('--self-test',action='store_true')
    args=ap.parse_args()
    if not any(vars(args).values()): ap.error("provide an explicit file or --self-test")
    info={"sample_rate":RATE,"pregain_q15":HEADROOM}
    try:
        recipe=DESIGN
        sections=[coefficients(k,*row) for k,row in enumerate(recipe)]
        if args.self_test: info["synthetic"]=self_test()
        if args.vendor:
            body=read(args.vendor)
            require(hashlib.sha256(body).hexdigest()==VENDOR_PIN, "different vendor build")
            info["vendor_outputs"]=endpoints(body, True)
        if args.tuning:
            body=read(args.tuning)
            require(hashlib.sha256(body).hexdigest()==PIN, "different build")
            levels,data=parse(body)
            candidate,table,metrics=fit(levels)
            require(candidate==recipe and table==sections, "fit changed")
            info.update(source_sha256=PIN,source_gain_raw=levels,model=metrics,dynamics=facts(data))
            info["odm"]=endpoints(body, False)
            require(metrics["peak_db"]<0 and metrics["rms_error_db"]<0.4 and metrics["max_error_db"]<0.8,
                    "model outside bounds")
        if args.header:
            verify_header(read(args.header),sections)
            info["header_match"]=True
        info.update(recipe_hz_q100_gain16=recipe,q27=sections)
    except (OSError, OverflowError, UnicodeError, ET.ParseError, AttributeError, ValueError, KeyError, TypeError):
        print('{"error":"profile_rejected"}',file=sys.stderr)
        return 1
    print(json.dumps(info,sort_keys=True,allow_nan=False))
    return 0


if __name__=="__main__":
    sys.exit(main())
