# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Regression cases for the paired tablet sleep reports."""
from pathlib import Path
import os
import runpy
import struct
import subprocess
import sys
import tempfile

reader = runpy.run_path(str(Path(__file__).resolve().parents[2] / "tools/lab/bench/check-sleep.py"))
check = reader["check"]
vote_summary = reader["vote_summary"]


def snapshot(n):
    return f'''kern.boottime: {{ sec = 100, usec = 0 }}
machdep.piano_sleep: on; state 1, pd=1, pdc=1; suspends {n} (aborted 0), last 14000 ms by timer, total {14000*n} ms; wakes: power-key 0 timer {n}; states wfi=0 pc={n*8} rail-pc=0 l3-off=0 cx-ret=0(err=0,den=0,last=0) llcc-off=0(err=0,den=0,last=0) (pd_resumes={n*8}, err=0, denied=0)
109
"muyu-display-depth" = 2
"muyu-display-phase" = "active"
"piano-dpu-panel" = "awake"
"piano-display-scanout" = Yes
"piano-display-power" = Yes
"piano-dpu-cold-sleeps" = {n}
"piano-dpu-cold-wakes" = {n}
"piano-dpu-cold-failures" = 0
"piano-dpu-frame-stalls" = 0
"muyu-display-restored" = 0
"piano-dpu-cold-diag" = "i1(df=5,f=1->6) i2(df=5,f=1->6)"
"IODisplayParameters" = {{"brightness"={{"min"=17,"value"=1163}}}}
"piano-wake-reason" = "timer"
"muyu-wake-promoted" = No
'''


def test_sleep_snapshot():
    before, after = snapshot(1), snapshot(2)
    check(before, after, "timer", 2, "pc")
    def with_direct(s, counts):
        return s.replace("denied=0)", f"denied=0); pd_direct={counts}")
    initial = with_direct(before, "1/0/0/0/0")
    reply = after.replace("pd_resumes=16", "pd_resumes=15")
    assert "direct returns pc +1" in check(initial, with_direct(reply, "2/0/0/0/0"), "timer", 2, "pc")
    for bad in (reply, with_direct(reply, "0/0/0/0/0"), with_direct(reply, "1/1/0/0/0"),
                with_direct(reply, "1/0/0/0/0"), with_direct(reply, "3/0/0/0/0"),
                with_direct(reply, "2/0/0/0"), with_direct(reply, "2/0/0/0/0/0"),
                with_direct(after.replace("pd_resumes=16", "pd_resumes=8"), "9/0/0/0/0")):
        try:
            check(initial, bad, "timer", 2, "pc")
        except ValueError:
            continue
        raise AssertionError("accepted inconsistent or entirely direct suspend")
    check(before + 'display pc=0x0', after + 'display pc=0x48', "timer", 2, "pc")
    for level, cpu in enumerate(("rail-pc", "l3-off", "cx-ret", "llcc-off"), 2):
        def deeper(data):
            n = 1 if data == before else 2
            data = data.replace("state 1,", f"state {level},")
            data = data.replace(f" pc={8*n}", " pc=0").replace(f" {cpu}=0", f" {cpu}={8*n}")
            if level >= 3:
                data = data.replace("rail-pc=0", f"rail-pc={2*n}").replace(f"pd_resumes={8*n}", f"pd_resumes={10*n}")
            return data
        check(deeper(before), deeper(after), "timer", 2, cpu)
        try:
            check(deeper(before), deeper(after).replace(f"{cpu}=16", f"{cpu}=8"), "timer", 2, cpu)
        except ValueError:
            continue
        raise AssertionError(f"accepted stale {cpu} counter")
    for key, replacement in (
        ("pd=1", "pd=0"), ("state 1,", "state 2,"),
        ("sec = 100", "sec = 101"), ("\n109\n", "\n110\n"),
        ("suspends 2", "suspends 1"), ("aborted 0", "aborted 1"),
        ("by timer", "by power-key"), ("timer 2", "timer 1"),
        ("power-key 0", "power-key 1"),
        (" pc=16", " pc=8"), ("pd_resumes=16", "pd_resumes=8"), ("pd_resumes=16", "pd_resumes=15"),
        ("denied=0", "denied=1"), ('cold-wakes" = 2', 'cold-wakes" = 1'),
        ('restored" = 0', 'restored" = 1'), ("i2(df=5", "i2(df=0"),
        ('"value"=1163', '"value"=0'), ('"active"', '"fault"'),
        ('promoted" = No', 'promoted" = Yes'),
    ):
        assert key in after
        try:
            check(before, after.replace(key, replacement), "timer", 2, "pc")
        except ValueError:
            continue
        raise AssertionError(f"invalid report accepted: {replacement}")


def test_adsp():
    verify = reader["check_adsp"]
    state = '"muyu-adsp-rails" = "gen=1 signal=1 accepted=1 clear=0 release-owed=0 failures=0 rc=0"'
    votes = ("adsp-at-park accepted=1\n"
             "piano-rpmh: suspend 3 cache (2.0): lcx.lvl(0x30030)=0x0/0x0, lmx.lvl(0x30040)=0x0/0x0")
    assert "accepted" in verify(state, state, votes)
    for bad, report in (
        (state.replace("gen=1", "gen=2"), votes),
        (state.replace("release-owed=0", "release-owed=1"), votes),
        (state.replace("signal=1", "signal=0"), votes),
        (state, votes.replace("accepted=1", "accepted=0")),
        (state, votes.replace("=0x0/", "=0x3/")),
        (state, votes.replace("lmx.lvl", "mx.lvl")),
    ):
        try:
            verify(state, bad, report)
        except ValueError:
            continue
        raise AssertionError("accepted incomplete ADSP handover")


def test_sleepstate():
    verify = reader["check_sleepstate"]
    before = ('"muyu-adsp-sleepstate" = "slot=1 live=1 awake=1 pending=0 '
              'sleep=1 wake=1 errors=0 see=-1"')
    after = before.replace("sleep=1 wake=1", "sleep=2 wake=2")
    assert verify(before, after)
    assert verify(before, after.replace("see=-1", "see=1"))
    for invalid in (before, "", after + "\n" + after,
                    *(after.replace(k, v) for k, v in (
                        ("slot=1", "slot=0"), ("live=1", "live=0"), ("awake=1", "awake=0"),
                        ("sleep=2", "sleep=3"), ("pending=0", "pending=1"), ("wake=2", "wake=1"),
                        ("errors=0", "errors=1"), ("see=-1", "see=2")))):
        try:
            verify(before, invalid)
        except ValueError:
            continue
        raise AssertionError("accepted unpaired sleepstate notification")


def test_vx():
    verify = reader["check_vx"]
    digest = "99ca81d4ad25f629b960aeaad20f0a58adb2fcae21bc6a4f38da4b441e594062"
    audit = {"power": {"sha256": {"sys_pm_vx.ko": digest},
                       "drv_names_cliffs": [[f"drv{i}" for i in range(26)]]}}
    before = '"muyu-vx-monitor" = "pending=0 request=0 restore=0 enter-rc=0 exit-rc=0 errors=0"'
    after = before.replace("request=0 restore=0", "request=1 restore=1")

    def window(tag, words):
        return "\n".join(f"vx-window {tag} {i:03d} " +
                         " ".join(f"{x:08x}" for x in words[i:i+16]) for i in range(0, 256, 16))

    start = [0x1fcc, 0x050003e8, 100, 0x204, 0, 0, 0, 0, 0, 0] + [0] * 246
    end = start.copy()
    end[3] = 0x060000  # changed data at an old time is not fresh
    end[10:18] = [200, 0x03000000, 0x400, 0, 0, 0, 0, 5]
    head = ("boundary hz=19200000 entry=4294967290,4294967294 wake=4294967696,4294967697\n"
            + window("entry", start) + "\n")
    report = head + window("wake", end)
    out = verify(before, after, report, audit)
    assert "drv5: 1/1 records, range 4..4" in out and "drv3: 1/1" in out and "drv24: 1/1" in out
    assert "drv0:" not in out and "drv2:" not in out and "drv26:" not in out
    assert "blockers unknown" in verify(before, after, head + window("wake", start), audit)
    quiet = end.copy()
    quiet[11:18] = [0] * 7
    observed = verify(before, after, head + window("wake", quiet), audit)
    assert "drv24: 0/1 records, range 0..0, total 0/5" in observed
    assert "no nonzero counters" in observed and "blockers unknown" not in observed
    # The AOP packs 25 slots at a 32-byte stride for RBSC too. Indices
    # 11 and 12 refer to one bit; 24 has no group despite being valid in CXPC.
    bits = [-1, -1, 0, -1, 1, 2, 3, 4, 5, 6, 7, 8, 8, 9, 9, 9, 10, 11, 12, 12, 12, 13, 13, 14, -1]
    audit["power"]["drv_names_cliffs"].append([f"rsc{i}" for i in range(15)])
    audit["aop"] = {"sha256": "ebad61e42e0c5a785811fd7c98574b1d1bceccae8b4cde3d992777a08d6a5f1e",
                    "rbsc_bits": bits}
    mode = '\n"muyu-vx-mode" = "rbsc"'
    rb = [0x1faa, 0x050003e8] + [0] * 254
    rb0 = head.splitlines()[0] + "\n" + window("entry", rb) + "\n"
    rb[2:10] = [100, 0x05030505, 0, 0x04000000, 4, 0, 0x02000000, 5]
    rb[10:18] = [200, 0x05010505, 0, 0, 0, 0, 0x03000000, 5]
    rb_report = rb0 + window("wake", rb)
    summary = verify(before + mode, after + mode, rb_report, audit)
    assert "rsc0: 2/2 records, range 1..3, total 4/10" in summary
    assert "rsc8: 1/2 records, range 0..4, total 4/10" in summary
    assert "rsc14: 2/2 records, range 2..3, total 5/10" in summary
    assert summary.count("  rsc") == 15 and "drv24" not in summary
    for a, b, v, board in (
            (before, after, rb_report, audit),
            (before + mode, after, rb_report, audit),
            (before + mode, after + mode, report, audit),
            (before + mode, after + mode, rb_report, {"power": audit["power"]}),
            (before + mode, after + mode, rb_report.replace("04000000", "02000000"), audit),
            (before + mode, after + mode, rb_report.replace("05030505", "05060505"), audit)):
        try:
            verify(a, b, v, board)
        except ValueError:
            continue
        raise AssertionError("accepted bad RBSC data")
    for bad in (report.replace("wake 016", "wake 000"), report.replace("wake 000", "wake unavailable"),
                report.replace("00001fcc", "0000ffcc"), report.replace("00001fcc", "000002aa"),
                report.replace("050003e8", "052003e8"), report.replace("000000c8", "00000064"),
                report.replace("000000c8", "00000191"), report.replace("03000000", "03010000"),
                report.replace("00000400", "00000600"), report.replace("19200000", "1000000"),
                head + window("wake", [0xffffffff] * 256), report[:-1]):
        try:
            verify(before, after, bad, audit)
        except ValueError:
            continue
        raise AssertionError("accepted malformed VX evidence")
    for invalid in (before, after.replace("errors=0", "errors=1"), after.replace("restore=1", "restore=0")):
        try:
            verify(before, invalid, report, audit)
        except ValueError:
            continue
        raise AssertionError("accepted missing or unconfirmed monitor request")


def test_dsp_resources():
    verify = reader["check_dsp_power"]
    record = """boundary hz=19200000 entry=80,100 wake=192000100,192000180
dsp-power rows=3 clients=0x100 event=0x214 feature=0x20240001
dsppm 0 t=101 ver=2 lat=10 ts=9 pd=2/3,3/0,0/0,0/0,0/0
q6-event 0 clk=1000 ab=10 ib=40 lat=1 ts=92
dsppm 1 t=96000101 ver=2 lat=20 ts=12 pd=2/0,3/0,0/0,0/0,0/0
q6-event 1 clk=1000 ab=10 ib=40 lat=1 ts=92
dsppm 2 t=192000099 ver=2 lat=20 ts=13 pd=2/1,3/0,0/0,0/0,0/0
q6-event 2 clk=2000 ab=4294967296 ib=40 lat=1 ts=191980899"""
    text = verify(record)
    assert "clients=2/3" in text and "before first sample" in text and "same timestamp" in text
    assert "AB=4294967296" in text and "age 1.000 ms" in text
    release = reader["check_dsp_release"]
    quiet = (record.replace("ts=12 pd=", "ts=19199980 pd=").replace("ts=13 pd=2/1", "ts=191980880 pd=2/0")
             .replace("1 clk=1000 ab=10 ib=40 lat=1 ts=92", "1 clk=1000 ab=0 ib=0 lat=1 ts=19200101")
             .replace("ab=4294967296 ib=40", "ab=0 ib=0"))
    assert "+1.000s, 2 samples" in release(quiet)
    for key, replacement in (("ts=19199980", "ts=9"), ("ts=19200101", "ts=92"),
                             ("ts=191980899", "ts=19200101"), ("ts=191980899", "ts=192000105"),
                             ("ts=191980880 pd=2/0", "ts=191980880 pd=2/1"),
                             ("clk=2000 ab=0", "clk=2000 ab=100"), ("pd=2/3", "pd=2/0"),
                             ("ab=10 ib=40", "ab=0 ib=0")):
        try:
            release(quiet.replace(key, replacement))
        except ValueError:
            continue
        raise AssertionError("ADSP release accepted on stale, active or unmatched readings")
    for a, b in (("rows=3", "rows=17"), ("clients=0x100", "clients=0"),
                 ("feature=0x20240001", "feature=0x20100001"), ("event=0x214", "event=0x1ffffc"),
                 ("t=96000101", "t=120"), ("t=192000099", "t=192000103"),
                 ("dsppm 2", "dsppm 1"), ("ver=2", "ver=0"), ("q6-event 1", "q6-event 0"),
                 ("q6-event 0 clk=1000", "q6-event 0 unavailable"), ("ib=40", "ib=18446744073709551616")):
        try:
            verify(record.replace(a, b, 1))
        except ValueError:
            continue
        raise AssertionError("accepted invalid DSP telemetry: " + a)


def test_dcvs_idle():
    verify = reader["dcvs_idle"]
    line = ("dcvs entry resolved=1 mc4=0x50010/0 sh5=0x50040/1 "
            "cache=0 boot=0 owned=0 tcs7=0x1/0/0 words=0 idle=1")
    wake = line.replace("entry", "wake")
    report = line + "\n" + wake
    assert verify(report) == (0x50010, 0, 0x50040, 1)
    for invalid in (line, report + "\n" + wake, wake + "\n" + line,
                    line + "\n" + wake.replace("0x50010", "0x50014")):
        try:
            verify(invalid)
        except ValueError:
            continue
        raise AssertionError("accepted missing, duplicate or inconsistent DCVS observations")
    for key, value in (("resolved=1", "resolved=0"), ("idle=1", "idle=0"),
                       ("cache=0", "cache=1"), ("boot=0", "boot=1"), ("owned=0", "owned=1"),
                       ("0x1/0/0", "0/0/0"), ("0x1/0/0", "1/1/0"), ("0x1/0/0", "1/0/1"),
                       ("words=0", "words=3"), ("0x50010", "0x50040"), ("0x50010", "0x50011"),
                       ("0x50010", "0x60000"), ("0x50040/1", "0x50040/256")):
        assert key in line
        try:
            verify(report.replace(key, value))
        except ValueError:
            continue
        raise AssertionError("accepted invalid DCVS state: " + value)


def test_dcvs_pair():
    check_pair = reader["check_dcvs_pair"]
    line = ("dcvs entry resolved=1 mc4=0x50058/0 sh5=0x5005c/1 "
            "cache=0 boot=0 owned=0 tcs7=0x1/0/0 words=0 idle=1")
    data = "\n".join([line, line.replace("entry", "wake"),
                      "tcs4 enable=0x7f wait=0 control=0 response=0 invalid=0",
                      "tcs5 enable=0x7fff wait=0 control=0 response=0x7fff invalid=0"])
    sleep = {(3+i//16, i%16): ("other", 0x30000+i*4, 0) for i in range(21)}
    wake = {(5, i): ("other", 0x30000+i*4, 1) for i in range(13)}
    for i, (name, addr) in enumerate((("MC4", 0x50058), ("SH5", 0x5005c))):
        sleep[4, 5+i] = name, addr, 0x60000000
        wake[5, 13+i] = name, addr, 0x60000001
    slots = {"sleep-tcs": sleep, "wake-tcs": wake, "fast-path-tcs": {}}
    assert "MC4/SH5" in check_pair(data, slots, 3)
    for rows, groups, n in (
            (data, slots, 2), (data.replace("0x50058", "0x50060"), slots, 3),
            (data.replace("response=0x7fff", "response=0x1fff"), slots, 3),
            (data.replace("response=0 ", "response=0x60 "), slots, 3),
            (data, {**slots, "fast-path-tcs": {(7, 0): wake[5, 13]}}, 3),
            (data, {**slots, "sleep-tcs": {**sleep, (4, 6): wake[5, 14]}}, 3),
            (data, {**slots, "wake-tcs": {**wake, (5, 1): ("alias", 0x50058, 1)}}, 3),
            (data, {**slots, "wake-tcs": {**wake, (5, 13): ("MC4", 0x50058, 1)}}, 3)):
        try:
            check_pair(rows, groups, n)
        except ValueError:
            continue
        raise AssertionError("incorrect DCVS power set accepted")


def test_ddr_query():
    verify = reader["check_ddr"]
    report = "boundary hz=19200000 entry=190000,192000 wake=400000,410000"
    data = [0xa1157a75, 19] + [0] * 99
    data[2:18:4] = [0xd4, 0xd3, 0x11, 0xd0]
    data[78 + 11:78 + 18] = [0xdeaddead] + [0xffffdead] * 3 + [0xdeaddead] * 3
    data[78 + 2] = 0x20004002
    entry = struct.pack("<101I", *data).hex()
    data[5] = 1
    wake = struct.pack("<101I", *data).hex()
    before = '"muyu-ddr-sequence" = 0'
    after = f'''"muyu-ddr-sequence" = 1
"muyu-ddr-report" = "n=1 entry=1,0,0,180000 wake=1,0,0,420000"
"muyu-ddr-entry" = <{entry}>
"muyu-ddr-wake" = <{wake}>'''
    output = verify(before, after, report)
    assert "2=0x20004002 (1,2)" in output and "0xd4 +0/4294967296t" in output
    assert "DDR mode window incomplete" in output
    timed = data.copy()
    timed[4:6] = [60000, 0]
    timed[16] = 180000
    split = verify(before, after.replace(wake, struct.pack("<101I", *timed).hex()), report)
    assert "0xd4 3.125 ms (25.00%)" in split and "0xd0 9.375 ms (75.00%)" in split
    assert "DDR frequency window incomplete" in split
    timed[4:6] = [0, 0]
    timed[16] = 240000
    idle = verify(before, after.replace(wake, struct.pack("<101I", *timed).hex()), report)
    assert "0xd0 12.500 ms (100.00%)" in idle and "0xd4 0.000 ms (0.00%)" in idle
    compare = reader["mc0_endpoint_summary"]
    sleep = {(3, 0): ("MC0", 0x50000, 0x40000000)}
    slots = {"sleep-tcs": sleep, "wake-tcs": {(5, 0): ("MC0", 0x50000, 0x6324fedc)}}
    assert "entry=0x20004002 (different)" in compare(slots, after)
    slots["wake-tcs"][5, 0] = ("MC0", 0x50000, 0x60004002)
    assert "wake=0x20004002 (WAKE)" in compare(slots, after)
    # The active value and the wake command can agree without a completion edge.
    assert "entry=0x0 (SLEEP)" in compare(slots, after.replace("02400020", "00000000"))
    assert "wake=0x4002 (different)" in compare(slots, after.replace("02400020", "02400000"))
    assert "unavailable" in compare({**slots, "sleep-tcs": {}}, after)
    sleep[3, 0] = ("MC0", 0x50000, 0x60004002)
    assert "(SLEEP/WAKE)" in compare(slots, after)
    for bad in (("SH0", 0x50000, 0), ("MC0", 0x50004, 0), ("MC0", 0x50000, 0x100000000)):
        try:
            compare({**slots, "sleep-tcs": {(3, 1): bad}}, after)
        except ValueError:
            continue
        raise AssertionError("accepted incorrect MC0 resource")
    try:
        compare({**slots, "sleep-tcs": {**sleep, (3, 1): sleep[3, 0]}}, after)
    except ValueError:
        pass
    else:
        raise AssertionError("accepted duplicate MC0 command")
    for bad in (after.replace("n=1", "n=2"), after.replace("180000", "210000"),
                after.replace("420000", "401000"), after.replace("entry=1,0,", "entry=0,-60,"),
                after.replace("addeadde", "00000000"), after.replace("02400020", "ffffffff"),
                after.replace("13000000", "11000000"), after.replace(wake, entry[:-4]),
                after.replace(entry, "OLD").replace(wake, entry).replace("OLD", wake)):
        try:
            verify(before, bad, report)
        except ValueError:
            continue
        raise AssertionError("accepted a stale or invalid DDR query")


def test_rscc():
    verify = reader["check_gpu_rscc"]
    before = ("machdep.muyu_gpu_suspend_stats: en=1 st=0 sus=0 res=0 fail=0 abort=0 err=0 "
              "hst=0 pst=0 rscc=0/0 pending=0 errors=0 status=0 ack=0")
    after = before.replace("sus=0 res=0", "sus=1 res=1").replace("rscc=0/0", "rscc=1/1")
    after = after.replace("status=0 ack=0", "status=0x1010000 ack=0x2")
    assert verify(before, after)
    for old, new in (("rscc=1/1", "rscc=1/0"), ("rscc=1/1", "rscc=2/2"),
                     ("pending=0", "pending=1"), ("errors=0", "errors=1"), ("fail=0", "fail=1"),
                     ("ack=0x2", "ack=0"), ("0x1010000", "0xffffffff"), ("0x1010000", "0x1000000")):
        try:
            verify(before, after.replace(old, new))
        except ValueError:
            continue
        raise AssertionError("accepted invalid RSCC result")


def test_ddr_collapse():
    data = [0xa1157a75, 19] + [0] * 99
    data[2:18:4] = [0xd4, 0xd3, 0x11, 0xd0]
    data[18] = 0xc80101
    data[78+11:78+18] = [0xdeaddead] + [0xffffdead] * 3 + [0xdeaddead] * 3
    encode = lambda rows: struct.pack("<101I", *rows).hex()
    entry = encode(data)
    data[7:9] = [2, 17_280_000]
    data[16] = data[20] = 1_920_000
    before = '"muyu-ddr-sequence" = 1'
    after = f'''"muyu-ddr-sequence" = 2
"muyu-ddr-report" = "n=2 entry=1,0,0,100000 wake=1,0,0,19300000"
"muyu-ddr-entry" = <{entry}>
"muyu-ddr-wake" = <{encode(data)}>'''
    report = ("boundary hz=19200000 entry=100000,100000 wake=19300000,19300000\n"
              "boundary ddr off=0x88 entry=0,0,0,0 wake=2,9600000,19200000,17280000")
    table = reader["check_ddr"](before, after, report)
    assert "0xd3 900.000 ms (90.00%)" in table
    assert "0xd0 frequency window (100.000 ms only)" in table
    check = reader["check_ddr_collapse"]
    assert "90.00% of CPU park" in check(after, report)
    for source, record in [(after, report.replace("wake=2,", "wake=1,")),
                           (after, report.replace("19200000,17280000", "500000,17280000")),
                           (after, report.replace("0x88", "0x68")),
                           (after, report.replace("17280000", "0")),
                           (after.replace("19300000", "21000000"), report)]:
        try:
            check(source, record)
        except ValueError:
            continue
        raise AssertionError("unpaired DDR collapse counters accepted")
    data[20] = 1
    mismatch = after[:after.index('"muyu-ddr-wake"')] + f'"muyu-ddr-wake" = <{encode(data)}>'
    assert "frequency window incomplete" in reader["check_ddr"](before, mismatch, report)


def test_origin():
    verify = reader["origin_summary"]
    words = ("origin drv2=1 ncpt=16 retained=3\n" +
             "".join(f"origin-enable {t} {1 if t == 0 else 0x8000 if t == 6 else 0:#x}\n" for t in range(7)) +
             "origin-word 0 0 0x50068 0x60000008 ACV\n"
             "origin-word 2 1 0x30000 0x4 cx.lvl\n"
             "origin-word 6 15 0x41d04 0x1 ldoe4+0x4\n"
             "origin-word 7 0 0x50058 0x60000001 MC4\n")
    slots = {"sleep-tcs": {(3, 0): ("ACV", 0x50068, 0x40000000)}, "wake-tcs": {}}
    lines = verify(words, slots)
    assert "ACTIVE enabled ACV(0x50068)=0x60000008 -> sleep/wake 0x40000000/-" in lines[1]
    assert "ACTIVE residue cx.lvl" in lines[2] and "WAKE ldoe4+0x4" in lines[3]
    assert "FAST_PATH history MC4" in lines[4]
    for key, replacement in (("retained=3", "retained=2"), ("drv2=1", "drv2=0"), ("ncpt=16", "ncpt=17"),
                             ("enable 6", "enable 5"), ("enable 5 0x0\n", ""), ("0x8000", "0x18000"),
                             ("6 15", "6 16"), ("6 15", "6 1"), ("2 1", "0 0"), ("7 0", "8 0"),
                             ("0x30000", "0"), ("0x60000001", "0x100000000"), ("0 0 0x50068", "0 1 0x50068")):
        try:
            verify(words.replace(key, replacement), slots)
        except ValueError:
            continue
        raise AssertionError("invalid initial DRV2 capture accepted")


def test_sn2():
    check = reader["sn2_summary"]
    qualified = reader["a1noc_status"]
    state = ("suspends 31 (aborted 0), flush 31 (s:22 w:14 busy:0 err:0); "
             "a1noc(n=31,ufs=1,usb=1,request=1,stage=1,check=1,restore=1,blocked=0)")
    assert "A1NOC suspend 31" in qualified(state)
    for key, replacement in (("n=31", "n=30"), ("ufs=1", "ufs=0"), ("usb=1", "usb=0"),
                             ("request=1", "request=0"), ("stage=1", "stage=0"), ("check=1", "check=0"),
                             ("restore=1", "restore=0"), ("blocked=0", "blocked=1"), ("s:22", "s:21")):
        try:
            qualified(state.replace(key, replacement))
        except ValueError:
            continue
        raise AssertionError("bad A1NOC handoff accepted")
    initial = {3: "0x50018 0x213c44f0 SN2", 4: "0x50010 0x613c44f0 SN0",
               7: "0x50018 0 SN2", 8: "0x50010 0x60004001 SN0"}
    origin = ("origin drv2=1 ncpt=16 retained=16\n" +
              "".join(f"origin-enable {t} 0\n" for t in range(7)) +
              "".join(f"origin-word 0 {i} {initial.get(i, '0x50000 0 MC0')}\n" for i in range(16)))
    for n in (1, 2, 3, 4):
        trial = int(n in (2, 3))
        data = (origin + f"sn2-test ready=3 requested={trial} staged={trial} checked={trial} "
                         f"restored={trial} blocked=0\n")
        for bank, count in enumerate((16, 5 + trial, 13 + trial, 0), 3):
            mask = (1 << count) - 1
            data += (f"tcs{bank} enable={mask:#x} wait=0 control=0 "
                     f"response={mask if bank == 5 else 0:#x} invalid=0\n")
        sleep = {(3+i//16, i%16): ("other", 0x60000+i, 0) for i in range(21+trial)}
        wake = {(5, i): ("other", 0x60000+i, 1) for i in range(13+trial)}
        sleep[3, 3] = ("SN0", 0x50010, 0)
        sleep[3, 4+trial] = ("SN3", 0x5001c, 0x40000000)
        wake[5, 3] = ("SN0", 0x50010, 0x20004001 if trial else 0x60004001)
        if trial:
            sleep[3, 4] = ("SN2", 0x50018, 0)
            wake[5, 4] = ("SN2", 0x50018, 0x613c44f0)
        slots = {"sleep-tcs": sleep, "wake-tcs": wake, "fast-path-tcs": {}}
        assert ("verified" if trial else "baseline") in check(data, slots, n)
        for invalid in (data.replace("ready=3", "ready=2"), data.replace("blocked=0", "blocked=1"),
                        data.replace("0x213c44f0", "0x20000000"), data.replace("enable 0 0", "enable 0 8"),
                        data.replace(f"restored={trial}", f"restored={1-trial}"),
                        data.replace("response=0x", "response=0x1")):
            try:
                check(invalid, slots, n)
            except ValueError:
                continue
            raise AssertionError("bad SN2 qualification accepted")
        for group, key in ((sleep, (3, 3)), (sleep, (3, 4)), (wake, (5, 3)), (wake, (5, 4))):
            saved = group[key]
            group[key] = (*saved[:2], saved[2] ^ 1)
            try:
                check(data, slots, n, True)
            except ValueError:
                pass
            else:
                raise AssertionError("bad SN2 readback accepted")
            group[key] = saved


def test_aop_log():
    verify = reader["aop_summary"]
    # A counter wrap in the firmware's low word is valid within a bounded interval.
    base = ("boundary hz=19200000 entry=4294967095,4294967100 wake=4294977200,4294977300\n"
            "drv2-channel valid=1 id=0x30200 samples=3 returns=1\n")
    old = base + ("aop7 valid=1 scans=3 start=4294967150 end=4294977100 known=35 changed=0 full=0 "
                  "torn=0 outside=0 saved=0 lost=0 max-cost=130\n")
    assert "no recognized fresh events" in verify(old)[1]
    previous = old + "aop7-prior 1\naop7-old 58 300 0 0x60000\n"
    assert "no recognized fresh events" in verify(previous)[1]
    assert "prior slot=58 tick32=300 RSC_NEED value=0x60000" in verify(previous)[-1]
    assert "requested=0x6 previous=0x0 ready=0x0 DDR-bits=0x6" in verify(previous)[-1]
    for raw, decoded in (("0x10000", "requested=0x1 previous=0x0 ready=0x0 DDR-bits=0x0"),
                         ("0x101", "requested=0x0 previous=0x1 ready=0x1 DDR-bits=0x0")):
        assert decoded in verify(previous.replace("0x60000", raw))[-1]
    assert "records=0" in verify(old + "aop7-prior 0\n")[-1]
    for change in (("-prior 1", "-prior 2"), ("aop7-prior 1\n", ""),
                   ("-prior 1", "-prior 1\naop7-prior 1"), ("-old 58", "-old 59"),
                   (" 300 ", " 0 "), (" 300 ", " 4294967296 "), (" 0 0x", " 6 0x"),
                   ("0x60000", "0x100000000"), ("-prior 1", "-prior 2\naop7-old 58 400 1 0")):
        try:
            verify(previous.replace(*change))
        except ValueError:
            continue
        raise AssertionError("invalid prior AOP record accepted")
    assert "unavailable" in verify(old.replace("valid=1 scans", "valid=0 scans"))[0]
    row = old.replace("changed=0", "changed=1").replace("saved=0", "saved=1")
    observed = row + "aop7-count 0 1\naop7-ev 50 0 0x40100\n"
    assert "DDR-bits=0x4" in verify(observed)[-1]
    for change in (("outside=0", "outside=1"), ("scans=3", "scans=4"), ("-ev 50", "-ev 12000"),
                   ("known=35", "known=60"), ("-count 0", "-count 20"), ("saved=1", "saved=0")):
        try:
            verify(observed.replace(*change))
        except ValueError:
            continue
        raise AssertionError("accepted malformed AOP event log")


def test_mc0_probe():
    verify = reader["mc0_summary"]
    data = "mc0-test staged=1 checked=1 restored=1 enable=0x1 wake=0x61285724"
    normal = "mc0-test staged=0 checked=0 restored=0 enable=0 wake=0"
    s = {(3, 0): ("MC0", 0x50000, 0x600007f2)}
    slots = {"sleep-tcs": s, "wake-tcs": {(5, 0): ("MC0", 0x50000, 0x61285724)}}
    assert "restored=1" in verify(data, slots, 2)
    for bad, n in ((normal, 2), (data, 1), (data, 3), (data.replace("checked=1", "checked=0"), 2),
                   (data.replace("restored=1", "restored=0"), 2), (data.replace("enable=0x1", "enable=0x2"), 2),
                   (data.replace("0x61285724", "0x600007f2"), 2)):
        try:
            verify(bad, slots, n)
        except ValueError:
            continue
        raise AssertionError("accepted incorrect or unconfirmed MC0 test")
    s[3, 0] = ("MC0", 0x50000, 0x40000000)
    assert "restored=0" in verify(normal, slots, 1)
    assert "restored=0" in verify(normal, slots, 3)
    try:
        verify(data, slots, 2)
    except ValueError:
        return
    raise AssertionError("accepted zero payload as a probe")


def test_display_rsc():
    verify = reader["check_display_rsc"]
    before = '"muyu-display-rsc-mode2" = "ready enter=0 exit=0 armed=0 errors=0 down=0x0 up=0x0"'
    after = '"muyu-display-rsc-mode2" = "up enter=1 exit=1 armed=0 errors=0 down=0x1000 up=0x0"'
    assert verify(before, after)
    assert verify(after, after.replace("=1 ", "=2 "))
    fault = '"muyu-display-rsc-mode2" = "exit-timeout enter=0 exit=0 armed=1 errors=2 seq-pc=0x1c"'
    try:
        verify(before, fault)
    except ValueError as error:
        assert "exit-timeout" in str(error) and "seq-pc=0x1c" in str(error)
    else:
        raise AssertionError("accepted failed display RSC")
    for bad in (before, after + after, after.replace("exit=1", "exit=0"),
                after.replace("down=0x1000", "down=0x0"), after.replace("up=0x0", "up=0x1000"),
                after.replace("0x1000", "0xffffffff"), after.replace("armed=0", "armed=1"),
                after.replace("errors=0", "errors=1"), after.replace("=1 ", "=2 ")):
        try:
            verify(before, bad)
        except ValueError:
            continue
        raise AssertionError("accepted stale or incomplete display RSC result")


def test_direct_key():
    before = snapshot(1) + "irqs hall:0 pon:7 rtc:9; rescue:1"
    after = (snapshot(2).replace("by timer", "by power-key")
             .replace("power-key 0 timer 2", "power-key 1 timer 1")
             .replace('= "timer"', '= "power-key"').replace('= No', '= Yes')
             + "irqs hall:0 pon:8 rtc:11; rescue:1")
    check(before, after, "power-key", 2, direct_key=True)
    for invalid in (after.replace("pon:8", "pon:7"), after.replace("rescue:1", "rescue:2")):
        try:
            check(before, invalid, "power-key", 2, direct_key=True)
        except ValueError:
            continue
        raise AssertionError("accepted a missing IRQ or recovered key as a direct wake")


def test_receipts():
    before = '"BusActiveSequence" = 2'
    after = '''"BusActiveSequence" = 3
"BusSleepSequence" = 3
"BusVoteConfirmed" = Yes
"BusVoteResult" = 0
"BusRetryPending" = No
"BusSleepVoteResult" = 0
"muyu-sensors-sleep" = "n=1 service=1 needed=0x3 acked=0x3 forced=0 elapsed=2"'''
    assert reader["check_bus"](before, after)
    assert reader["check_sensor_drain"](before, after)
    current = after + '''
kern.boottime: { sec = 1234, usec = 0 }
suspends 1 (aborted 0)
"muyu-sensors-client" = "apss"
"muyu-sensors-state" = "streaming"
"muyu-sensors-accel-rx" = 61'''
    follow = current.replace("= 61", "= 81")
    client = '"muyu-sensors-client" = "apss"'
    verify = reader["check_sensor_resume"]
    assert "apss, post-wake accel sequence 61 -> 81" in verify(client, current, follow)
    for key, replacement in (("1234", "1235"), ("suspends 1", "suspends 2"), ("n=1", "n=2"),
                             ("apss", "ssc"), ("streaming", "disabled"), ("= 81", "= 61"),
                             ("= 81", "= 1"), ("= 81", "= 4294967296"), ("accel-rx", "missing")):
        try:
            verify(client, current, follow.replace(key, replacement))
        except ValueError:
            continue
        raise AssertionError("sensor follow-up accepted without a new sample in the same cycle")
    for fn, key, replacement in [
        ("check_bus", "Confirmed\" = Yes", "Confirmed\" = No"),
        ("check_bus", 'ActiveSequence" = 3', 'ActiveSequence" = 2'),
        ("check_bus", 'SleepVoteResult" = 0', 'SleepVoteResult" = 49'),
        ("check_bus", 'Pending" = No', 'Pending" = Yes'),
        ("check_sensor_drain", "service=1", "service=0"),
        ("check_sensor_drain", "n=1", "n=2"),
        ("check_sensor_drain", "acked=0x3", "acked=0x1"),
        ("check_sensor_drain", "forced=0", "forced=1"),
    ]:
        try:
            reader[fn](before, after.replace(key, replacement))
        except ValueError:
            continue
        raise AssertionError(f"accepted invalid receipt: {replacement}")


def test_video():
    sample = '''kern.boottime: { sec = 22, usec = 1 }
"muyu-display-mmcx-registered" = Yes
"piano-video-vt-ready" = 1
"piano-video-vt-quarantine" = 0
"piano-video-vt-enc-frames" = 10
"piano-video-vt-dec-frames" = 20
"piano-video-vt-errors" = 0
"piano-video-vt-dropped" = 0
"piano-video-vt-refused" = 0
'''
    verify = reader["check_video"]
    decoded = sample.replace("= 20", "= 140")
    assert "+120 decoded" in verify(sample, decoded, True)
    assert "+0 decoded" in verify(sample, sample)
    for bad in (sample, decoded.replace("= 140", "= 10"), decoded.replace("= Yes", "= No"),
                decoded.replace("sec = 22", "sec = 23"), decoded.replace('ready" = 1', 'ready" = 0'),
                *(decoded.replace(f'{k}" = 0', f'{k}" = 1')
                  for k in ("errors", "dropped", "refused", "quarantine"))):
        try:
            verify(sample, bad, True)
        except ValueError:
            continue
        raise AssertionError("accepted stale, failed or absent hardware decode")

    display = runpy.run_path(str(Path(reader["__file__"]).with_name("check-display-cycles.py")))["check"]
    left = snapshot(1) + sample.split("\n", 1)[1]
    right = left.replace('dec-frames" = 20', 'dec-frames" = 140')
    # Three of the five rawvt cycles had no output at the immediate sample.
    # A later valid image counts only if no errors appeared along the way.
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        immediate = snapshot(2) + sample.split("\n", 1)[1]
        final = immediate.replace('dec-frames" = 20', 'dec-frames" = 159')
        (d / "before").write_text(left)
        (d / "after").write_text(immediate)
        (d / "awake").write_text(final)
        cmd = [sys.executable, reader["__file__"], str(d / "before"), str(d / "after"),
               "--cpu", "pc", "--depth", "2", "--reason", "timer", "--require-vt-decode"]
        assert subprocess.run(cmd, capture_output=True).returncode
        cmd += ["--wake-followup", str(d / "awake")]
        result = subprocess.run(cmd, capture_output=True, text=True, check=True)
        assert "+0 decoded" in result.stdout and "+139 decoded" in result.stdout
        for suffix, good, bad in [
            ("after", 'errors" = 0', 'errors" = 1'),
            ("after", 'dec-frames" = 20', 'dec-frames" = 160'),
            ("awake", "total 28000", "total 29000"),
            ("awake", "suspends 2", "suspends 3"),
            ("awake", "\n109\n", "\n110\n"),
            ("awake", 'frame-stalls" = 0', 'frame-stalls" = 1'),
            ("awake", 'errors" = 0', 'errors" = 1'),
            ("awake", 'dec-frames" = 159', 'dec-frames" = 20'),
        ]:
            original = (d / suffix).read_text()
            assert good in original
            (d / suffix).write_text(original.replace(good, bad))
            assert subprocess.run(cmd, capture_output=True).returncode
            (d / suffix).write_text(original)
    log = """13:32:49 0 phase=active brightness=1200
13:32:49 1 requesting display sleep
13:32:50 1 phase=active brightness=1200
13:32:51 1 phase=blanked brightness=0
13:32:52 1 phase=blanked brightness=0
13:32:53 1 phase=active brightness=1200
13:32:53 2 requesting display sleep
13:32:55 2 phase=blanked brightness=0
13:32:57 2 phase=active brightness=1200
PASS cycles=2 WindowServer=109
"""
    assert "+120 decoded" in display(left, right, log, require_decode=True)
    assert "2 display cycles" in display(snapshot(1), snapshot(1), log)
    for end, record in [
        (left, log), (right.replace("suspends 1", "suspends 2"), log),
        (right.replace('frame-stalls" = 0', 'frame-stalls" = 1'), log),
        (right.replace('errors" = 0', 'errors" = 1'), log),
        (right.replace("sec = 100", "sec = 101"), log),
        (right.replace("\n109\n", "\n110\n"), log), (right, log.replace("109", "110")),
        (right, log.replace("cycles=2", "cycles=1")), (right, log.replace("2 requesting", "3 requesting")),
        (right, log.replace("blanked brightness=0", "blanked brightness=1")),
        (right, log.replace("2 phase=active", "2 phase=fault")),
        (right, log.split("13:32:57")[0] + "Timeout\n"),
        (right, log + "unexpected disconnect\n"),
    ]:
        try:
            display(left, end, record, require_decode=True)
        except ValueError:
            continue
        raise AssertionError("accepted an incomplete display cycle or failed hardware decode")

    def frames(inputs, hits, misses):
        return (f'"piano-video-vt-dec-frames-in" = {inputs}\n'
                f'"piano-video-vt-zc-hits" = {hits}\n'
                f'"piano-video-vt-zc-misses" = {misses}\n')
    start = left + frames(20, 20, 0)
    finish = right + frames(169, 20, 120)
    trace = """V6 mixed-arena slot=1 lazy fallback RAW allocated count=3 (71 MiB) separate backing sid=56360005
V6 native open ok slot=1 session 56360005 codec 3 3840x2160 10bit OPP 5 (533 MHz) zc 0
V6 native close session 56360005 slot 1 result 0 gone 0 ETB 149 EBD 149 PSC 1 decoded 149 drain-ack 0 LAST 0 STOP 1/1 CLOSE 1 held 0 watchdog 0 fault-bits 00000000
"""
    assert "149 decoded, 120 copied" in display(start, finish, log, fallback_log=trace)
    for invalid in ("", trace + trace, "\n".join(reversed(trace.splitlines())),
                    *(trace.replace(a, b) for a, b in (
                        ("zc 0", "zc 1"), ("slot=1 session", "slot=2 session"),
                        ("sid=56360005", "sid=56360004"), ("held 0", "held 1"),
                        ("EBD 149", "EBD 148"), ("watchdog 0", "watchdog 1"),
                        ("decoded 149", "decoded 0"), ("fault-bits 00000000", "fault-bits 00000001")))):
        try:
            display(start, finish, log, fallback_log=invalid)
        except ValueError:
            continue
        raise AssertionError("accepted unrelated, incomplete or failed fallback session")
    for stats in (frames(169, 140, 0), frames(170, 20, 120), frames(169, 20, 119)):
        try:
            display(start, right + stats, log, fallback_log=trace)
        except ValueError:
            continue
        raise AssertionError("accepted unrelated or missing RAW copies")


def test_trace_off():
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / "before").write_text(snapshot(1))
        args = [sys.executable, reader["__file__"], str(d / "before"), str(d / "after"),
                "--depth", "2", "--reason", "timer", "--cpu", "pc", "--require-trace-off"]
        marker = "--- piano_sleep_votes ---\ndisabled\n"
        (d / "after").write_text(snapshot(2) + "\n" + marker)
        result = subprocess.run(args, text=True, capture_output=True, check=True)
        assert "Vote tracing disabled" in result.stdout
        for incompatible in ("--require-ddr-collapse", "--require-rpmh-trace", "--require-adsp",
                             "--require-dcvs-idle", "--require-sleep-complete"):
            result = subprocess.run(args + [incompatible], text=True, capture_output=True)
            assert result.returncode and "require vote tracing" in result.stderr
        for missing in ("", marker.replace("disabled", ""), marker + "unverified\n"):
            (d / "after").write_text(snapshot(2) + "\n" + missing)
            result = subprocess.run(args, text=True, capture_output=True)
            assert result.returncode and "tracing-disabled marker" in result.stderr


def test_manual_window():
    key = reader["check_key_sleep"]
    old = ("machdep.sm8750_policy: level 2 (acting); display on; battery; sleep on (wake mask 0x1); "
           "blanked 0; lid 1 (state 1, tbl 0, chg 0); keys 3 (blanks 0, wakes 1, sleeps 2, supp 0);")
    new = old.replace("keys 3", "keys 4").replace("sleeps 2", "sleeps 3").replace("wakes 1", "wakes 2")
    assert "once" in key(old, new)
    for bad in (old, new.replace("keys 4", "keys 5"), new.replace("sleeps 3", "sleeps 2"),
                new.replace("blanks 0", "blanks 1"), new.replace("supp 0", "supp 1")):
        try:
            key(old, bad)
        except ValueError:
            continue
        raise AssertionError("unconfirmed power-key sleep accepted")
    script = Path(__file__).resolve().parents[2] / "tools/lab/bench/sleep-window.sh"
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / script.name).write_bytes(script.read_bytes())
        # The mock hardware reports one sleep only after the appropriate
        # request or readiness marker. No real power tools may run here.
        for name, body in {
            "sysctl": """n=0
if [ -f requested ] || grep -qs '^ready for manual sleep$' run/status; then n=1; fi
echo "on; max 60 s; suspends $n (aborted 0)"
""",
            "pmset": """case "$1" in
  -g) echo "Now drawing from 'AC Power'" ;;
  sleepnow) echo requested >> requested ;;
  *) exit 1 ;;
esac
""",
            "ioreg": """echo '"ExternalConnected" = Yes'""",
            "sleep": """printf '%s\\n' "$1" >> waits
""",
            "sleep-snapshot.sh": """sysctl -n machdep.piano_sleep
echo '"muyu-display-phase" = "active"'""",
        }.items():
            (d / name).write_text("#!/bin/sh\n" + body + "\n")
            (d / name).chmod(0o700)
        env = dict(os.environ, PATH=tmp + ":/bin:/usr/bin")
        # Check the requested delays directly. The wall clock guard only
        # bounds a hung child, including tool startup on parallel CI workers.
        def waits():
            seen = [int(v) for v in (d/"waits").read_text().splitlines()]
            (d/"waits").unlink()
            return seen

        for manual in (True, False):
            args = ["--manual"] if manual else []
            subprocess.run(["sh", str(d/script.name), *args, "--connected", "run"], cwd=d,
                           env=env, timeout=30, check=True)
            assert waits() == [2, 2, 2, 2, 6]
            assert (d/"run/status").read_text() == "done\n"
            assert (d/"requested").exists() == (not manual)
            assert "suspends 1" in (d/"run/awake").read_text()
            if manual:
                (d/"run").rename(d/"manual")
            else:
                assert (d/"requested").read_text() == "requested\n"

        # Simulate a 30-minute battery trial without changing the host's
        # power state. Reject a different timer before issuing any request.
        (d/"requested").unlink()
        (d/"run").rename(d/"short")
        (d/"pmset").write_text((d/"pmset").read_text().replace("AC Power", "Battery Power"))
        (d/"caffeinate").write_text("""#!/bin/sh
case "$1" in
  -d) echo hold >held ;;
  -u) touch active ;;
  *) exit 2 ;;
esac
""")
        (d/"caffeinate").chmod(0o700)
        (d/"ioreg").write_text("""#!/bin/sh
case "$2" in
  PianoDpu) test -f active && echo '"muyu-display-phase" = "active"'; exit 0 ;;
esac
echo '"ExternalConnected" = No'
echo '"AppleRawExternalConnected" = No'
echo '"IsCharging" = No'
echo '"TelemetryValid" = Yes'
if [ -f requested ] && [ -f old-gauge ]; then
    echo '"MuyuStandbyGauge" = {"Sequence"=2,"NowPort"=1,"ResumePort"=1,"NowBattery"=1,"ResumeMs"=1800000}'
else
    if [ -f requested ]; then touch old-gauge; fi
    echo '"MuyuStandbyGauge" = {"Sequence"=1,"NowPort"=1,"NowBattery"=1,"ResumeMs"=400}'
fi
""")
        cmd = ["sh", str(d/script.name), "--standby-seconds", "1800", "--battery"]
        mismatch = subprocess.run([*cmd, "wrong"], cwd=d, env=env, timeout=5, capture_output=True)
        assert mismatch.returncode and not (d/"requested").exists() and (d/"wrong/failed").is_file()
        (d/"sysctl").write_text((d/"sysctl").read_text().replace("max 60 s", "max 1800 s"))
        for bad in ("0", "0123", "0.5", "100000", "-1"):
            result = subprocess.run([*cmd[:3], bad, "--battery", "invalid"], cwd=d, env=env,
                                    timeout=5, capture_output=True)
            assert result.returncode == 2 and not (d/"invalid").exists()
        subprocess.run([*cmd, "run"], cwd=d, env=env, timeout=30, check=True)
        assert waits() == [2] * 31 + [6]
        assert (d/"requested").read_text() == "requested\n"
        assert (d/"run/status").read_text().strip() == "done"
        assert (d/"run/standby-seconds").read_text().strip() == "1800"
        assert (d/"run/settle.log").read_text().count('epoch=') == 31
        assert "suspends 1" in (d/"run/awake").read_text()
        assert (d/"held").exists() and (d/"active").exists()
        assert '"Sequence"=2' in (d/"run/power.after").read_text()

        # USB-PD source mode reports battery power even with the cable
        # connected. Wait for an actual NCM active -> inactive transition.
        (d/"requested").unlink()
        with_port = (d/"ioreg").read_text()
        (d/"ioreg").write_text(with_port.replace('"NowPort"=1,', ''))
        result = subprocess.run([*cmd, "legacy"], cwd=d, env=env, timeout=30, capture_output=True)
        assert result.returncode and "Missing USB role" in (d/"legacy/failed").read_text()
        assert not (d/"requested").exists() and not (d/"waits").exists()
        (d/"ioreg").write_text(with_port)
        (d/"ifconfig").write_text("""#!/bin/sh
test "$1" = en2 || exit 2
if [ ! -f seen ]; then
    touch seen
    echo 'status: active'
elif [ ! -f detached ]; then
    touch detached
    echo 'status: active'
elif [ -f reconnect ] && [ -f requested ]; then
    echo 'status: active'
else
    echo 'status: inactive'
fi
""")
        (d/"ifconfig").chmod(0o700)
        guarded = [*cmd[:4], "--wait-usb", "en2", "--battery"]
        subprocess.run([*guarded, "usb"], cwd=d, env=env, timeout=30, check=True)
        assert waits() == [2] * 32 + [6]
        usb = (d/"usb/usb").read_text()
        assert usb.startswith("detached=") and "\nverified=" in usb
        for name in ("detached", "seen", "requested"):
            (d/name).unlink()
        (d/"reconnect").touch()
        fail = subprocess.run([*guarded, "mixed"], cwd=d, env=env, timeout=30, capture_output=True)
        assert fail.returncode and "reconnected" in (d/"mixed/failed").read_text()
        assert (d/"mixed/awake").exists() and (d/"mixed/after").exists()
        (d/"requested").unlink()
        (d/"ioreg").write_text((d/"ioreg").read_text().replace('"ResumePort"=1', '"ResumePort"=3'))
        fail = subprocess.run([*cmd, "source"], cwd=d, env=env, timeout=30, capture_output=True)
        assert fail.returncode and "unplugged resume cycle" in (d/"source/failed").read_text()
        assert (d/"source/awake").exists()


def test_window():
    window = reader["power_window"]
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / "status").write_text("done\n")
        def sample(which, epoch, mah, external=False, age=1):
            online = "Yes" if external else "No"
            (d / f"power.{which}").write_text(
                f"epoch={epoch}\nNow drawing from '{'AC Power' if external else 'Battery Power'}'\n"
                f'"ExternalConnected" = {online}\n"AppleRawExternalConnected" = {online}\n'
                f'"IsCharging" = No\n"UpdateTime" = {epoch-age}\n'
                f'"AppleRawCurrentCapacity" = {mah}\n"Voltage" = 4100\n')
        sample("before", 100, 4000)
        sample("wake", 167, 3999)
        sample("after", 172, 3998)
        assert "100 mA" in window(d, "battery", 60000)
        sample("after", 172, 4000)
        assert "no measurable" in window(d, "battery", 60000)
        sample("after", 172, 3998, age=50)
        assert "unavailable" in window(d, "battery", 60000)
        sample("wake", 167, 3999, external=True)
        try:
            window(d, "battery", 60000)
        except ValueError:
            return
        raise AssertionError("accepted mixed power window")


def test_standby_gauge():
    with tempfile.TemporaryDirectory() as tmp:
        d = Path(tmp)
        (d / "status").write_text("done\n")
        (d / "standby-seconds").write_text("1800\n")
        t0 = 1700000000
        def sample(which, epoch, seq, now, entry, resume):
            numbers = {"Sequence": seq}
            for k, v in (("Now", now), ("Entry", entry), ("Resume", resume)):
                numbers[k + "Port"] = 1
                for key, value in zip(("Cycle", "Ms", "Uah", "Uv", "Battery"), v):
                    numbers[k + key] = value
            gauge = ",".join(f'"{k}"={v}' for k, v in numbers.items())
            text = (f"epoch={epoch}\nNow drawing from 'Battery Power'\n"
                    '"ExternalConnected" = No\n"AppleRawExternalConnected" = No\n"IsCharging" = No\n'
                    f'"TelemetryValid" = Yes\n"UpdateTime" = {epoch}\n'
                    f'"AppleRawCurrentCapacity" = {now[2] // 1000}\n"Voltage" = {now[3] // 1000}\n'
                    f'"MuyuStandbyGauge" = {{{gauge}}}\n')
            (d / f"power.{which}").write_text(text)
            return text
        zero = (0, 0, 0, 0, 0)
        entry = (13, 1000*t0, 7000123, 4100000, 1)
        resume = (15, 1000*(t0+1810), 6954873, 3900000, 1)
        later = (16, 1000*(t0+1815), 6953000, 3900000, 1)
        sample("before", t0, 4, entry, zero, zero)
        sample("wake", t0+1803, 4, entry, zero, zero)
        valid = sample("after", t0+1816, 5, later, entry, resume)
        estimate = reader["standby_gauge"](d, 1800000)
        assert estimate["ma"] == 90 and estimate["mw"] == 360 and estimate["mwh"] == 181
        assert "360.0 mW" in reader["power_window"](d, "battery", 1800000)
        (d/"usb").write_text(f"detached={t0-61}\nverified={t0+1816}\n")
        assert "360.0 mW" in reader["power_window"](d, "battery", 1800000)
        (d/"usb").write_text(f"detached={t0-61}\nverified={t0+600}\n")
        try:
            reader["power_window"](d, "battery", 1800000)
        except ValueError as error:
            assert "USB link" in str(error)
        else:
            raise AssertionError("premature cable return accepted")
        (d/"usb").unlink()
        for a, b in [('"Sequence"=5', '"Sequence"=4'), ('"EntryBattery"=1', '"EntryBattery"=0'),
                     ('"EntryPort"=1', '"EntryPort"=3'), ('"ResumePort"=1', '"ResumePort"=2'),
                     ('"NowPort"=1', '"NowPort"=0'), ('"NowPort"=1,', ''),
                     ('"ResumeCycle"=15', '"ResumeCycle"=16'), ('"ResumeMs"=1700001810000', '"ResumeMs"=0'),
                     ('"ResumeUah"=6954873', '"ResumeUah"=7000123'), ('"EntryUv"=4100000', '"EntryUv"=0'),
                     ('"NowBattery"=1', '"NowBattery"=1,"NowBattery"=1'), ('"TelemetryValid" = Yes', '"TelemetryValid" = No')]:
            assert a in valid
            (d / "power.after").write_text(valid.replace(a, b))
            try:
                reader["power_window"](d, "battery", 1800000)
            except ValueError:
                continue
            raise AssertionError(f"accepted invalid standby pair: {b}")
        (d / "power.after").write_text(valid)
        try:
            reader["power_window"](d, "battery", 60000)
        except ValueError:
            return
        raise AssertionError("accepted an early timer wake as a full standby window")


def test_rtc_timer():
    verify = reader["check_rtc_timer"]
    a = "wakes: timer 2; irqs hall:0 pon:0 rtc:40 foreign:0, rtc_feeds:38 rtc_fail:0, pon_arm:1 rtc_arm:1"
    b = "wakes: timer 3; irqs hall:0 pon:0 rtc:60 foreign:0, rtc_feeds:57 rtc_fail:0, pon_arm:1 rtc_arm:1"
    assert "19 maintenance, 1 final" in verify(a, b)
    assert "0 maintenance" in verify(a, b.replace("rtc:60", "rtc:41").replace("feeds:57", "feeds:38"))
    # With the long timer the kernel elapsed-time check finished 2 ms past
    # the limit. All 163 RTC interrupts were service events during suspend.
    prefix = "machdep.piano_sleep: on; max 1800 s; "
    pre = prefix + a
    post = (prefix + "last 1800002 ms by timer, " + b.replace("rtc:60", "rtc:203")
            .replace("rtc_feeds:57", "rtc_feeds:201"))
    assert "163 maintenance, kernel timer reached 1800 s" in verify(pre, post)
    for bad in (post.replace("1800002", "1799999"), post.replace("1800002", "1801000"),
                post.replace("max 1800", "max 60"), post.replace("by timer", "by power-key"),
                post.replace("rtc:203", "rtc:202")):
        try:
            verify(pre, bad)
        except ValueError:
            continue
        raise AssertionError("wrong RTC deadline accepted")
    for old, new in [("timer 3", "timer 2"), ("feeds:57", "feeds:58"), ("rtc:60", "rtc:61"),
                     ("rtc:60", "rtc:39"), ("rtc_fail:0", "rtc_fail:1"), ("rtc_arm:1", "rtc_arm:0"),
                     ("foreign:0", "foreign:1"), ("pon:0", "pon:1")]:
        try:
            verify(a, b.replace(old, new))
        except ValueError:
            continue
        raise AssertionError(f"unpaired RTC interrupt: {new}")


def test_apss():
    before = snapshot(1) + "; smem apss 2/0.999s adsp 7/1.200s*"
    after = snapshot(2) + "; smem apss 5/14.200s adsp 12/9.000s*"
    assert "APSS +3/13201 ms" in check(before, after, "timer", 2)
    assert "APSS unavailable" in check(before, after.replace("14.200s", "14.200s*"), "timer", 2)
    try:
        check(before, after.replace("5/14.", "1/14."), "timer", 2)
    except ValueError:
        return
    raise AssertionError("accepted decreasing APSS counter")


def test_mmcx():
    before = snapshot(1)
    after = snapshot(2) + "mmcx_rel=1(d=0,v=0); mmcx_last(n=2,d=1,v=1,allow=1,sleep=zero)"
    assert "MMCX d=1 v=1" in check(before, after, "timer", 2, require_mmcx=True)
    blocked = after.replace("v=1,allow=1", "v=0,allow=0").replace("zero", "absent")
    assert "allow=0" in check(before, blocked, "timer", 2)
    for invalid in [snapshot(2), blocked, after.replace("n=2,", "n=1,"),
                    after.replace("mmcx_rel=1", "mmcx_rel=0"), after.replace("d=1,v=1", "d=0,v=1"),
                    *(after.replace("zero", slot) for slot in ("unknown", "absent", "nonzero", "multiple"))]:
        try:
            check(before, invalid, "timer", 2, require_mmcx=True)
        except ValueError:
            continue
        raise AssertionError("accepted invalid MMCX release")


def test_flush():
    before = snapshot(1) + "rpmh_flush=1, flush 2 (s:4 w:5 busy:1 err:0)"
    after = snapshot(2) + "rpmh_flush=1, flush 3 (s:4 w:5 busy:1 err:0)"
    assert "4 sleep, 5 wake" in check(before, after, "timer", 2, require_flush=True)
    for key, value in (("flush=1", "flush=0"), ("flush 3", "flush 2"),
                       ("s:4", "s:0"), ("w:5", "w:0"), ("busy:1", "busy:2"), ("err:0", "err:1")):
        try:
            check(before, after.replace(key, value), "timer", 2, require_flush=True)
        except ValueError:
            continue
        raise AssertionError(f"accepted invalid flush: {value}")


def test_boundary():
    summary = reader["boundary_summary"]
    lines = [
        "boundary hz=19200000 entry=19200000,19200100 wake=38399900,38400000",
        "boundary apss off=0x40 entry=4,10000,15000,5000 wake=5,19300000,38300000,19005000",
        "boundary adsp off=0x80 entry=7,12100000,10000000,100 wake=7,12100000,10000000,100",
        "boundary adsp_island unavailable",
        "boundary aosd off=0x48 entry=0,0,0,0 wake=0,0,0,0",
        "boundary cxsd unavailable",
        "boundary ddr off=0x88 entry=0,0,0,0 wake=1,20000000,30000000,10000000",
    ]
    lines.extend(f"edge tcs{i} en=0/0 comparable=0 issued=0 fresh=0 retained=0 unknown=0" for i in range(3, 7))
    result = "\n".join(summary(lines, {}, ["ddr"]))
    assert "adsp at park +0/999.995 ms carried-in open-at-wake" in result
    assert "ddr at park +1/520.833 ms" in result
    assert "aosd at park +0/0.000 ms" in result
    for old, new in (("19200000,19200100", "19200000,39000000"),
                     ("38300000", "39000000"), ("19005000", "21000000"),
                     ("wake=5,", "wake=3,"), ("wake=5,", "wake=5,0,0,"),
                     ("wake=1,", "wake=0,"), ("hz=19200000", "hz=0"),
                     ("fresh=0", "fresh=1"), ("tcs6", "tcs5")):
        broken = [s.replace(old, new) for s in lines]
        try:
            summary(broken, {}, ["ddr"])
        except ValueError:
            continue
        raise AssertionError(f"bad boundary accepted: {new}")


def test_vote_readback():
    # Use an address different from the current board to exercise cmd-db lookup.
    after = (snapshot(2) + "rpmh_flush=1, flush 3 (s:2 w:1 busy:0 err:0) "
             "mmcx_rel=1(d=0,v=1); mmcx_last(n=2,d=1,v=1,allow=1,sleep=zero)")
    ddr = "piano-rpmh: suspend 2 delta ddr-stats: lpm0xd4:+0"
    vx = "piano-vx: wake ro@0xc320000(nz=0,ff=0,w0=0x0,w1=0x0)"
    votes = f"""suspend=2 drv2=1
piano-rpmh: suspend 2 sleep-tcs (2.0): tcs3[0] MC0(0x50000)=0x40000000, tcs3[1] mmcx.lvl(0x30100)=0x0
piano-rpmh: suspend 2 wake-tcs (1.0): tcs5[0] mmcx.lvl(0x30100)=0x6
piano-rpmh: suspend 2 fast-path-tcs (0): none
piano-rpmh: suspend 2 cache (1.0): mmcx.lvl(0x30100)=0x6/0x0
{ddr}
{vx}
end"""
    result = vote_summary(votes, after, require_flush=True)
    assert "sleep-tcs (2) nonzero payloads: none" in result
    assert ddr in result and vx in result
    # The last plan can differ without a requested fresh flush.
    vote_summary(votes, after.replace("s:2", "s:21"))
    for status in ("unavail", "unavail(all-ff)", "off"):
        unavailable = votes.replace(vx, f"piano-vx: wake {status}").replace(
            "lpm0xd4:+0", "unavailable (magic=0x0/0x0 n=0/0)")
        result = vote_summary(unavailable, after)
        assert f"piano-vx: wake {status}" in result and "unavailable (magic=" in result
    split = votes.replace(vx, vx[:-1].replace("nz=0", "nz=2") +
                          ",+0x4=0x1\npiano-vx: wake +0x8=0x2)")
    assert "+0x8=0x2)" in vote_summary(split, after)
    for invalid, report in (
        (votes, after.replace("s:2", "s:21")),
        (votes, after.replace("w:1", "w:13")),
        (votes.replace("0x30100)=0x0", "0x30100)=0x6"), after),
        (votes.replace("0x30100", "0x30120", 1), after),
        (votes.replace("mmcx.lvl", "gfx.lvl", 1), after),
        (votes.replace("0x50000", "0x30100"), after),
        (votes.replace("mmcx.lvl", "gfx.lvl"), after),
        (votes.replace(ddr, ""), after),
        (votes.replace(vx, ""), after),
        (split.replace("piano-vx: wake +0x8=0x2)", ""), after),
    ):
        try:
            vote_summary(invalid, report, require_flush=True)
        except ValueError:
            continue
        raise AssertionError("accepted inconsistent readback")


def test_rpmh():
    def with_stats(n, entries, seconds):
        return snapshot(n) + (
            f"; rpmh aosd {entries} entries {seconds} s, cxsd 0 entries 0.000 s, "
            "ddr 0 entries 0.000 s [@0x48/0x68/0x88]; smem apss 0/0.000s"
        )

    before = with_stats(1, 7, "1.999")
    after = with_stats(2, 9, "3.001")
    result = check(before, after, "timer", 2, "pc", ["aosd"])
    assert "aosd +2/1002 ms" in result and "ddr +0/0 ms" in result
    missing = after.replace("0x88", "-")
    assert "ddr unavailable" in check(before, missing, "timer", 2)
    for data, domains in (
        (snapshot(2), ["aosd"]), (missing, ["ddr"]), (after, ["aosd", "cxsd"]),
        (with_stats(2, 7, "2.000"), ["aosd"]), (with_stats(2, 8, "1.999"), ["aosd"]),
        (with_stats(2, 6, "2.000"), []), (with_stats(2, 8, "1.998"), []),
        (after.replace("0x48", "0x58"), []),
    ):
        try:
            check(before, data, "timer", 2, "pc", domains)
        except ValueError:
            continue
        raise AssertionError("accepted invalid RPMh delta")


if __name__ == "__main__":
    test_sleep_snapshot()
    test_adsp()
    test_sleepstate()
    test_vx()
    test_dsp_resources()
    test_dcvs_idle()
    test_dcvs_pair()
    test_ddr_query()
    test_ddr_collapse()
    test_rscc()
    test_display_rsc()
    test_mc0_probe()
    test_origin()
    test_sn2()
    test_aop_log()
    test_direct_key()
    test_receipts()
    test_window()
    test_standby_gauge()
    test_rtc_timer()
    test_manual_window()
    test_trace_off()
    test_video()
    test_apss()
    test_mmcx()
    test_flush()
    test_boundary()
    test_vote_readback()
    test_rpmh()
