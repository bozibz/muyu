# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Exercise the ordered controls and passive monitor with no live services."""
from pathlib import Path
import shutil
import subprocess
import tempfile

from test_execution_session import HERE, harness, stub

TAG = "b" * 64
EPOCH = "1122334455667788"


def setup(d):
    env = harness(d)
    (d/"bench/Contents/Resources/NeuralMLP.mlmodelc").mkdir(parents=True)
    (d/"neural/t937").mkdir(parents=True)
    (d/"neural/c937").mkdir(parents=True)
    raw = (HERE/"check-ordered.sh").read_text().replace("base=/private/var/db/muyu-npu", "base=$D")
    raw = raw.replace("/Applications/UniXNU Bench.app", "$D/bench")
    assert "/Applications/" not in raw and "/private/" not in raw
    (d/"probe.sh").write_text(raw)
    shutil.copy2(HERE/"check-ordered.awk", d/"check-ordered.awk")
    shutil.copy2(HERE/"check-traffic.awk", d/"check-traffic.awk")
    stub(d/"bin/codesign", '[[ $1 == --verify ]] || exit 92\nexit "$SIGNATURE"')
    stub(d/"bin/plutil", 'echo "Example Bench"')
    stub(d/"bin/pgrep", '[[ $1 == -x ]] || exit "$IDLE"\necho 501')
    stub(d/"bin/caffeinate", '''[[ $MODE != observe ]] || exit 99
if [[ $MODE == resident* ]]; then
    [[ $# == 109 && ${14##*/} == t937 && ${109##*/} == c939 ]] || exit 96
fi
echo invoked > "$D/invoked"
cat "$D/client"''')
    stub(d/"muyu-mlp-system", '''[[ $MODE == observe && $1 == identity && $4 == 501 ]] || exit 98
[[ $5 == "$D/bench/Contents/MacOS/Example Bench" ]] || exit 97
cat "$D/identity"''')
    stub(d/"bin/sleep", '''cat "$D/next" > "$D/ane/execution.stats"
cat "$D/obs" > "$D/ane/observation.stats"
cat "$D/traffic" > "$D/ane/traffic.stats"
cat "$D/new.caps" > "$D/current"
cat "$D/after" > "$D/identity"''')
    return env


def window(d, env, mode, n=1, expected=0, fault="", key="t937", first=0, compact=False):
    active = mode != "observe"
    c = 48 if compact else (3200 if key == "t937" else 5120)
    kind, contract = ("compact","o2") if compact else ("ordered","o1")
    unit = 1280 if fault == "wrong-size" else c
    exits = (n+7)//8
    identity = TAG + " 4500.012500\n"
    marker = d/"invoked"
    marker.unlink(missing_ok=True)
    (d/"identity").write_text(identity)
    (d/"after").write_text(identity.replace("4500", "4501") if fault == "reused" else identity)
    line = (f"sample=0 mode={mode} halfwords=8192 unequal_layer=6930 unequal_step=0 "
            f"references_differ=6930 tag={TAG}\n")
    if fault == "bad-output":
        line = line.replace("step=0","step=1")
    if mode.startswith("resident"):
        client = "async" if mode.endswith("-async") else "url"
        rows = [line.replace("sample=0",f"sample={i}").replace("mode="+mode,"mode="+client)
                for i in range(96)]
        if fault == "missing-output": rows.pop()
        if fault == "repeated-index": rows[80] = rows[79]
        if fault == "new-client": rows[50] = rows[50].replace(TAG, "a"*64)
        if fault == "late-error": rows[-1] = rows[-1].replace("step=0","step=1")
        line = "".join(rows)
    (d/"client").write_text(line)
    entity = TAG if fault!="foreign" else "c"*64
    for end in [False, True]:
        f = first + n*end
        last = 2+f
        epoch = "1122334455667789" if end and fault=="restarted" else EPOCH
        revision = 1 + int(end and (n>0 or fault in ("load-only","open-only","prepared","reject-map")))
        closed = int(bool(first))+end*exits
        header = f"v1 101 {epoch} {revision} {f} {f} {unit*f} {f} {closed} 0 0 0 0 1 0\n"
        for i in range(max(1,f-15), f+1):
            header+=f"r {i} {2+i} {kind} 0 1 2 {unit} {unit} {unit} 1 00000000 1\n"
        obs = f"{contract} 101 {epoch} {revision} {f} 0 {int(bool(f))}\n"
        if f:
            obs+=f"o {entity} {f} {f//2} {f*unit} {last}\n"
        if fault in ("rotate","wrong-eviction"):
            assert first==8
            obs=f"{contract} 101 {epoch} {revision} {f} 0 8\n"
            for slot in range(8):
                if end and slot==int(fault=="wrong-eviction"):
                    obs+=f"o {TAG} {n} 0 {n*unit} {last}\n"
                else:
                    obs+=f"o {str(slot+1)*64} 1 0 {unit} {slot+3}\n"
        if end:
            if fault == "dropped": obs=obs.replace(f" {f} 0 1\n",f" {f} 1 1\n")
            if fault == "skew": obs=obs.replace(f"{epoch} {revision}",f"{epoch} 1")
            if fault == "stale": obs=obs.rsplit(" ",1)[0]+f" {last-1}\n"
            if fault == "missing": obs=obs.splitlines()[0]+"\n"
            if fault == "truncated": header=header.splitlines()[0]+"\n"
            if fault == "wrong-contract": header=header.replace(" "+kind+" "," dense3 ",1)
            if fault == "switched": obs=obs.replace(contract+" 101","o1 101" if compact else "o2 101",1)
            if fault == "earlier": header=header.replace(" compact "," ordered ",1)
            if fault == "status": header=header.replace("00000000","e00002c0",1)
            if fault == "no-write": header=header.replace(" 0 1 2 "," 0 1 1 ",1)
            if fault == "mix": obs=obs.replace(f"o {TAG} {f} ",f"o {TAG} {f-1} ")
        gen = 4 if end and fault=="new-epoch" else 3
        trace = f"t1 101 {epoch} {revision} {f} {gen}\n"
        for stage in ("open","create","populate","prepare","map","execute","other"):
            hits = f if stage=="execute" else 0
            if end:
                if fault=="open-only" and stage=="open": hits=1
                if fault=="load-only" and stage=="create": hits=1
                if fault=="prepared" and stage=="prepare": hits=1
                if fault=="reject-map" and stage=="map": hits=1
                if fault=="extra-submit" and stage=="execute": hits+=1
            done=hits-int(end and fault=="busy-stage" and stage=="execute")
            failed=int(end and ((fault=="reject-map" and stage=="map") or
                                (fault=="reject-submit" and stage=="execute")))
            code = "e00002c2" if failed else "00000000"
            trace+=f"s {stage} {hits} {done} {failed} {code}\n"
        (d/("traffic" if end else "ane/traffic.stats")).write_text(trace)
        (d/("next" if end else "ane/execution.stats")).write_text(header)
        (d/("obs" if end else "ane/observation.stats")).write_text(obs)
        ok = closed*12+f+int(end and fault=="extra")
        maps = closed*3+int(end and fault=="wrong-map")
        (d/("new.caps" if end else "current")).write_text(
            f"stats : boot=1/1 faults=0 invokes={ok+closed} (ok={ok} err={closed}) mmap={maps} munmap={maps}\n")
    arg = "16" if mode.startswith("resident") else key if active else "30"
    p = subprocess.run(["bash", d/"probe.sh", mode, arg], text=True,
                       env=dict(env,MODE=mode,SIGNATURE=str(int(fault=="signature")),IDLE=str(int(fault!="busy"))),
                       capture_output=True, timeout=8)
    assert p.returncode==expected,(mode,n,expected,p.returncode,fault,p.stdout,p.stderr)
    if expected==0:
        assert f"matched_frames={n} " in p.stdout
        if compact: assert "native_path=execute " in p.stdout
    if expected==9 and compact:
        status={"load-only":"created_without_execute","prepared":"prepared_without_execute",
                "open-only":"contact_without_execute"}.get(fault,"no_native_calls")
        assert f"native_path={status} " in p.stdout
    if fault in ("reject-map","reject-submit"):
        assert "native_path=driver_rejection" in p.stdout and "last=0xe00002c2" in p.stderr
    if not active:
        assert not marker.exists()
    assert TAG not in p.stdout
    if mode.startswith("resident") and expected==18 and n==95:
        assert "partial coverage 95/96" in p.stderr


def placement(d, env):
    # The parent checks the order, summaries and independent exit codes.
    # The actual child gates are exercised above with paired snapshots.
    stub(d/"check-ordered.sh", '''echo "$1" >> "$D/order"
case "$1" in
    url)
        if [[ -f "$D/again" ]]; then rc=$LAST
        else echo 1 > "$D/again"; rc=$FIRST; fi ;;
    async) rc=$OTHER ;;
    memory) rc=$MEM ;;
    *) exit 99 ;;
esac
if (( !rc )); then echo "verified immediate submitter and ordered graph mode=$1 profile=$PROFILE"; fi
exit "$rc"''')
    stub(d/"bin/caffeinate", '''echo "${11}" >> "$D/order"
case "${11}" in
    plan-url) echo "plan_only=url preferred=CCCCC ane_supported=5/5" ;;
    plan-memory) echo "plan_only=memory preferred=A?A?A ane_supported=3/5" ;;
    *) exit 98 ;;
esac''')
    for first,last,mem,other,profile,expected in (
            (0,0,8,9,"compact",0), (9,0,0,0,"compact",9), (8,0,0,0,"compact",8),
            (0,9,0,0,"compact",9), (0,0,0,18,"compact",18), (0,0,0,0,"ordered",18)):
        (d/"again").unlink(missing_ok=True)
        (d/"order").write_text("")
        p=subprocess.run(["bash",d/"probe.sh","placement","t937"], env=dict(env,IDLE="1",PROFILE=profile,
            FIRST=str(first),LAST=str(last),OTHER=str(other),MEM=str(mem)),capture_output=True,text=True,timeout=10)
        assert p.returncode==expected,(p.returncode,p.stdout,p.stderr)
        if expected!=18:
            assert (d/"order").read_text().splitlines()==["url","async","memory","url","plan-url","plan-memory"]


def main():
    with tempfile.TemporaryDirectory() as tmp:
        d=Path(tmp)
        env=setup(d)
        for mode in ("url","async","memory"):
            window(d,env,mode)
            window(d,env,mode,key="c937",first=2)
            window(d,env,mode,0,9)
        for n,first in [(1,0),(3,2),(16,8),(41,0),(160,55)]:
            window(d,env,"observe",n,first=first)
        for fault in ["foreign","restarted","dropped","skew","stale","missing","truncated",
                      "wrong-contract","status","no-write","mix","extra","wrong-map"]:
            window(d,env,"observe",41,18,fault)
        window(d,env,"observe",0,9)
        window(d,env,"observe",1,74,"reused")
        window(d,env,"observe",1,73,"signature")
        window(d,env,"url",1,5,"bad-output")
        window(d,env,"url",1,3,"busy")
        window(d,env,"url",1,18,"wrong-size")
        window(d,env,"async",2,18)
        window(d,env,"url",1,0,"rotate",first=8)
        window(d,env,"url",1,18,"wrong-eviction",first=8)
        for mode in ("url","async","memory"):
            window(d,env,mode,compact=True)
            window(d,env,mode,key="c937",first=3,compact=True)
            window(d,env,mode,0,9,compact=True)
        window(d,env,"observe",160,first=55,compact=True)
        window(d,env,"url",1,0,"rotate",first=8,compact=True)
        for fault in ["foreign","restarted","wrong-contract","switched","earlier","mix","wrong-size"]:
            window(d,env,"observe",41,18,fault,compact=True)
        window(d,env,"url",1,18,"switched")
        for fault in ["load-only","prepared","open-only"]:
            window(d,env,"observe",0,9,fault,compact=True)
        for fault in ["new-epoch","busy-stage","extra-submit","reject-submit"]:
            window(d,env,"url",1,18,fault,compact=True)
        window(d,env,"url",0,18,"reject-map",compact=True)
        for mode in ("resident", "resident-async"):
            window(d,env,mode,96,first=9,compact=True)
            for n,status in [(0,9),(95,18),(97,18)]:
                window(d,env,mode,n,status,compact=True)
            for fault in ("missing-output","repeated-index","new-client","late-error"):
                window(d,env,mode,96,5,fault,compact=True)
            window(d,env,mode,96,18)
        placement(d,env)
    print("PASS ordered/compact URL, async, memory and observation. 22 positive windows and 59 refusals.")
    print("PASS six placement sequences. Neither warm-only execution nor a memory-only result qualifies.")


if __name__=="__main__":
    main()
