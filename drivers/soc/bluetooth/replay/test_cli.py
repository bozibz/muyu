#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Synthetic codec trace and H2 transport tests. No real calls, files or peripherals."""
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile


def suffix(coding, host, rate, path=0):
    fmt = lambda n: struct.pack("<BHH", n, 0, 0)
    frame = struct.pack("<II", 8000, 8000) + fmt(coding)*2 + struct.pack("<HHII",60,60,rate,rate)
    frame += fmt(host)*2 + struct.pack("<HH8BHHB",16,16,2,2,0,0,path,path,0,0,12,0x380,2)
    assert len(frame) == 57
    return frame.hex()


NB, WB = suffix(2,4,16000), suffix(5,4,32000)
RAW, SWB = suffix(3,3,8000), suffix(6,6,8000)
FEATURES = ["BEGIN", "HF AT+BRSF=128", "AG +BRSF: 512", "AG OK", "HF AT+BAC=1,2,3", "AG OK"]
SETUP = ["HF AT+BCC", "AG OK", "AG +BCS: 2", "HF AT+BCS=2", "AG OK"]
DUPLEX = ["TX 240","RX 0 240","TX 120","RX 0 120"]
PASSIVE = ["BEGIN", "ACCEPT "+NB, "STATUS 0", "SYNC 0 0 0 0 0 2", "RX 0 48", "CLOSE", "END"]


def offer(codec):
    return ["AG +BCS: "+str(codec), "HF AT+BCS="+str(codec), "AG OK"]


def link(body, air=3, media=DUPLEX):
    return ["SETUP "+body,"STATUS 0",f"SYNC 2 12 2 60 60 {air}",*media,"CLOSE"]


def timed(items, interval=7500):
    return "".join(f"{index*interval} {s}\n" for index, s in enumerate(items)).encode("ascii")


def run(exe, transport):
    count = 0
    with tempfile.TemporaryDirectory(prefix="voice-trace-") as tmp:
        path = Path(tmp) / "private-contents"

        def check(rows, rc=0, swb=False, file=path, error=None):
            nonlocal count
            if rows is not None:
                file.write_bytes(timed(rows) if isinstance(rows,list) else rows)
            proc = subprocess.run([exe,"--trace",file]+(["--allow-lc3"] if swb else []),
                                  stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15)
            assert proc.returncode == rc and not proc.stderr, (count, proc.returncode)
            result = json.loads(proc.stdout)
            assert result["consistent"] == (not rc)
            if error:
                assert result["error"] == error
            assert not any(term in proc.stdout for term in
                           (b"private",b"555123",b"AT+",b"BRSF",b"060504030201",str(tmp).encode()))
            count += 1
            return result

        flow = FEATURES+SETUP+link(WB)+["END"]
        result = check(flow)
        assert result["confirmed"]["msbc"] == 1 and result["routes"]["msbc_pcm"] == 1
        assert result["links"]["both"] == 1 and result["tx_bytes"] == result["rx_bytes"] == 360
        assert result["max_rx_gap_us"] == result["max_tx_gap_us"] == 15000
        assert result == check(timed(flow)[:-1])
        assert result["device_verified"] is False
        assert result == check([s.replace("BRSF=128","BRSF=255") for s in flow])
        assert check(PASSIVE)["links"]["rx_only"] == 1
        mixed = check(flow+PASSIVE)
        assert mixed["sessions"] == mixed["opened"] == 2 and mixed["confirmed"]["msbc"] == 1
        assert mixed["links"]["both"] == mixed["links"]["rx_only"] == 1
        default = check(["BEGIN","HF AT+BRSF=0","AG +BRSF: 0","AG OK","END"])
        assert default["default_cvsd"] == 1 and default["confirmed"]["cvsd"] == 0
        assert check(FEATURES+offer(1)+link(NB,2)+["END"])["confirmed"]["cvsd"] == 1
        assert check(FEATURES+SETUP+link(RAW)+["END"])["unresolved"] == 1
        assert check(["BEGIN"]+link(suffix(5,4,32000,1),3,[])+["END"])["routes"]["external"] == 1
        assert check(["BEGIN"]+link(WB,3,[])+["END"])["links"]["quiet"] == 1
        assert check(["BEGIN"]+link(WB,3,["TX 120"])+["END"])["links"]["tx_only"] == 1
        assert check(["BEGIN"]+link(WB,3,["RX 2 0","TX 120"])+["END"])["links"]["tx_only"] == 1
        assert check(["BEGIN"]+link(WB,3,["TX 119","RX 2 0"])+["END"])["odd_pcm"] == 1
        assert check(FEATURES+offer(3)+link(SWB)+["END"],1,error="unsupported")
        assert check(FEATURES+offer(3)+link(SWB)+["END"],swb=True)["confirmed"]["lc3"] == 1
        assert check(FEATURES+SETUP+link(NB,2)+["END"],1)["codec_mismatch"] == 1
        assert check(FEATURES+offer(1)+link(WB)+["END"],1)["codec_mismatch"] == 1
        assert check(FEATURES+SETUP+link(WB,2)+["END"],1)["air_mismatch"] == 1
        assert check(FEATURES+SETUP+["SETUP "+WB,"STATUS 12","END"])["rejected"] == 1
        assert check(FEATURES+["AG +BCS: 2","AG ERROR","END"])["rejected"] == 1
        fallback=FEATURES+SETUP+["SETUP "+WB,"STATUS 0","SYNCERR 17"]+offer(1)+link(NB,2)+["END"]
        f=check(fallback)
        assert f["rejected"]==1 and f["opened"]==1 and f["confirmed"]["cvsd"]==f["confirmed"]["msbc"]==1
        loss = check(["BEGIN"]+link(WB,3,["RX 1 240","RX 2 0","RX 3 80","CHANGE 6 2 30 30"])+["END"])
        assert all(loss[k]==1 for k in ("rx_suspect","rx_missing","rx_empty","rx_partial"))
        assert loss["clean_rx_bytes"] == 0 and loss["rx_bytes"] == 320
        check(timed(FEATURES,5000000),1,error="timeout")
        check(FEATURES+SETUP[:-1]+["END"],1,error="incomplete")
        check(FEATURES+SETUP[:-1]+link(WB)+["END"],1,error="sequence")
        check(FEATURES+["HF ATD555123","END"],1,error="control")
        check(FEATURES+["AG +BCS: 2","HF AT+BCS=1"],1,error="sequence")
        for i in range(1,len(flow)):
            check(flow[:i],1)
        for item in ("TX 0","TX -1","TX 256","TX 0xff","RX 4 22","RX 0 256","RX 0 0 2",
                     "RX 1","TX 3 private","CHANGE 256 0 1 1","END","BEGIN","AG OK","CLOSE x"):
            check(["BEGIN"]+link(RAW,3,[item])+["END"],1)
        for bad in ("SETUP 0","SETUP "+RAW[:-1],"SETUP "+RAW+"00","ACCEPT "+"xy"*57,
                    "SETUP"+"A"*175,"END","HF  AT+BRSF=128","STATUS 1","AG OK","BEGIN",
                    "RX 0 32","CLOSE","AT+CLIP=555123","HF AT+BRSF=99999"):
            check(["BEGIN",bad],1)
        for raw in (b"0 BEGIN\r\n",b"\x00",b"0 BEGIN\n\n",b"-1 BEGIN",b"86400000001 BEGIN",
                    b"0 BEGIN \n",b"5 BEGIN\n3 END",b"0 BEGIN\n"+b"A"*161):
            check(raw,1)
        longgap = timed(["BEGIN"]+link(WB,3,["TX 30","TX 30"])+["END"],5000000000)
        assert check(longgap)["max_tx_gap_us"] == 5000000000
        check(b"",2,error="input")
        with path.open("wb") as stream:
            stream.truncate((64<<20)+1)
        check(None,2,error="input")
        alias=Path(tmp)/"alias"
        path.write_bytes(timed(flow))
        alias.symlink_to(path)
        check(None,2,file=alias,error="input")
        fifo=Path(tmp)/"pipe"
        os.mkfifo(fifo)
        for obj in (fifo,Path(tmp),Path(tmp)/"absent"):
            check(None,2,file=obj,error="input")
        examples = Path(__file__).resolve().parent
        for name, route in (("cvsd-accept", "cvsd_pcm"), ("msbc-setup", "msbc_pcm"),
                            ("transparent", "transparent"), ("lc3-metadata", "lc3"),
                            ("cvsd-fallback", "cvsd_pcm")):
            example = check(None, file=examples/(name + ".txt"), swb=route=="lc3")
            assert example["links"]["both"] == 1 and example["routes"][route] == 1
        # 57-byte framing only. No audio decoder is used for these cases.
        body = bytes([0xad])+bytes(range(56))
        for data,ok in ((b"",False),(body,True),(body*12,True),(body*1024,True),(body*1025,False),
                        (body[:-1],False),(bytes(57),False),(body+b"\x01",False)):
            p=subprocess.run([transport],input=data,capture_output=True,timeout=15)
            assert p.returncode==(0 if ok else (1 if data==bytes(57) else 2))
            assert not p.stderr and p.stdout==(data if ok else b"")
            count+=1
    print(f"Voice trace and synthetic H2 transport: {count} CLI cases passed")


if __name__=="__main__":
    run(Path(sys.argv[1]).resolve(),Path(sys.argv[2]).resolve())
