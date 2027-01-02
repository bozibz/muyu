# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Replay client choices, driver receipts and caps on an isolated mock transport."""
from pathlib import Path
import subprocess
import tempfile

from test_execution_session import harness


def trial(root, env, mode, cost, status, bad=""):
    control = mode == "metal"
    take = cost <= 950
    count = 0 if control else 12 if take else 9
    labels = ["metal_device=fixture driver_extension=1"]
    for i in range(1,13):
        paired = not control and i<=9
        npu = paired or (not control and take)
        gpu = control or paired or not take
        selected = "gpu" if gpu else "memory"
        labels.append(f"sample={i-1} mode={mode} original=0/5 dense=0/0 split=0/0 attempted={8*int(npu)} "
                      f"failed=0 mismatched=0 selected={selected} exact=1 memory=3/5 memory_wrong=0 unequal=0,0,0")
        active = not control and i>=9
        state = 3 if control else 1 if not active else 2 if take else 0
        labels.append(f"frame={i} candidate={'none' if control else 'memory'} candidate_plan={'0/0' if control else '3/5'} "
                      f"attempted={int(gpu)+2*int(npu)} mismatch=0 failed=0 timeout=0 selected={selected} "
                      f"next={state} pairs={0 if control else min(8,i-1)} cycles={int(active)} "
                      f"neural_first={int((paired and i>1 and i%2==1) or not gpu)} gpu_ns={1000*gpu} neural_ns={cost*npu} "
                      f"median_gpu_ns={1000*active} median_neural_ns={cost*active} gpu_wrong=0 neural_wrong=0")
    rows = ([192,192,192,520,528,512]*2)[:count]
    if bad == "order":
        rows[0], rows[3] = rows[3], rows[0]
    if bad == "extra":
        rows.append(192)
    if bad == "truncated":
        labels.pop()
    if bad == "claimed":
        labels[-1] = labels[-1].replace(f"median_neural_ns={cost}", "median_neural_ns=1")
    if bad == "provider":
        labels[-1] = labels[-1].replace("candidate_plan=3/5", "candidate_plan=5/5")
    changes = {"other": ("driver_extension=1","driver_extension=0"), "fallback": ("mismatched=0","mismatched=8"),
               "partial": ("gpu_wrong=0",""), "deadline": ("timeout=0","timeout=2"),
               "unverified": ("exact=1","exact=0"), "phase": ("neural_first=0","neural_first=1")}
    log = "\n".join(labels)+"\n"
    if bad in changes:
        log = log.replace(*changes[bad],1)
    (root/"client").write_text(log)
    old = "v1 101 0000000000000123 1 0 0 0 0 0 0 0 0 0 0 0\n"
    new = f"v1 101 0000000000000123 2 {len(rows)} {len(rows)} {sum(rows)} {len(rows)} 1 0 0 0 0 1 0\n"
    for i, p in enumerate(rows):
        slot = int(bad=="binding" and i==5)
        new += f"r {i+1} {i+2} dense3 0 {slot} 2 {p} {p} {p} 1 00000000 1\n"
    caps = "stats : boot=1/1 faults=0 invokes=0 (ok=0 err=0) mmap=0 munmap=0\n"
    (root/"ane/execution.stats").write_text(old)
    (root/"new").write_text(new if rows else old)
    (root/"current").write_text(caps)
    (root/"new.caps").write_text(caps if not rows else
        f"stats : boot=1/1 faults=0 invokes={len(rows)+13} (ok={len(rows)+12} err=1) mmap=3 munmap=3\n")
    p = subprocess.run(["bash",root/"check.sh","mlp-"+mode,"series"],env={**env,"CLIENT_RC":"0"},
                       text=True,capture_output=True,timeout=10)
    if p.returncode!=status:
        raise AssertionError((mode,cost,bad,status,p.returncode,p.stdout[-250:],p.stderr[-250:]))


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        env = harness(root)
        (root/"neural").mkdir()
        trial(root,env,"metal",0,0)
        trial(root,env,"metal",0,18,"extra")
        trial(root,env,"adaptive",950,0)
        trial(root,env,"adaptive",951,9)
        for case in ["order","extra","truncated","claimed","other","partial","deadline","unverified","phase","binding","provider"]:
            trial(root,env,"adaptive",600,18,case)
        trial(root,env,"adaptive",600,9,"fallback")
    print("PASS Metal-only, selected, slower and 13 inconsistent cooperation windows")
