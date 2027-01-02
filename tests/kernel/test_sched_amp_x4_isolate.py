#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract sched_amp_x4_isolate.h from the XNU patch and run ASan/UBSan host tests."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / "kernel/experimental/xnu-12377.121.6/muyu-sm8635-x4-prime-isolation.patch"
HOST_TEST_C = ROOT / "tests/kernel/sched_amp_x4_isolate_host.c"


def extract_new_file(patch_text: str, rel_path: str) -> str:
    """Extract a newly created file's content from a git unified diff."""
    marker = f"diff --git a/{rel_path} b/{rel_path}"
    lines = patch_text.splitlines()
    start = None
    for idx, line in enumerate(lines):
        if line == marker:
            start = idx
            break
    if start is None:
        raise AssertionError(f"missing {marker!r} in {PATCH}")

    out: list[str] = []
    in_hunk = False
    for line in lines[start + 1 :]:
        if line.startswith("diff --git "):
            break
        if line.startswith("@@ "):
            in_hunk = True
            continue
        if not in_hunk:
            continue
        if line.startswith("+"):
            out.append(line[1:])
        elif line.startswith(" "):
            out.append(line[1:])
        elif line.startswith("\\"):
            continue
    if not out:
        raise AssertionError(f"extracted empty file for {rel_path}")
    return "\n".join(out) + "\n"


def check_patch_invariants(patch_text: str) -> None:
    """Verify key kernel wiring invariants in the patch."""
    if 'TUNABLE_WRITEABLE(uint32_t, muyu_x4_isolate, "muyu-x4-isolate", 1);' not in patch_text:
        raise AssertionError("muyu-x4-isolate must remain TUNABLE_WRITEABLE with default 1")
    if "bool fg_wants = muyu_x4_pset_has_fg_user(pset, THREAD_NULL);" not in patch_text:
        raise AssertionError("sched_amp_choose_thread must cache fg_wants once before loop")
    if "muyu_x4_pset_has_fg_user(pset, candidate)" in patch_text:
        raise AssertionError("sched_amp_choose_thread must not re-scan inside cqe_foreach_element")
    if "!muyu_x4_pset_is_saturated(pset)" not in patch_text:
        raise AssertionError("choose_processor active_map must gate X4 stripping on !saturated")
    if "diff --git a/osfmk/kern/sched_rt.c b/osfmk/kern/sched_rt.c" not in patch_text:
        raise AssertionError("patch must hook osfmk/kern/sched_rt.c for RT P-core preference")
    if patch_text.count("sched_amp_x4_pick_rt_cpu(cpu_map, pset->cpu_state_map[PROCESSOR_IDLE],") != 2:
        raise AssertionError("sched_rt.c must steer both idle and non_realtime_map RT paths onto P-cores first")
    if "sched_amp_x4_rt_fasttrack_ok(cpuid, fasttrack_map, muyu_amp_prime_get_mask())" not in patch_text:
        raise AssertionError("sched_prim.c must guard RT fast-track against preempting X4 when a P-core is available")
    if "if (muyu_x4_isolate != 0u && pset->pset_type == PSET_AMP_P) {\n+\t\t\t\t\t\t\tif (thread->sched_pri < BASEPRI_RTQUEUES)" not in patch_text:
        raise AssertionError("choose_processor idle-hint path must gate RT threads away from prime-bias when muyu_x4_isolate != 0")
    if "bool other_fg = muyu_x4_pset_has_fg_user(pset, thread);" not in patch_text:
        raise AssertionError("sched_amp_thread_avoid_processor must check other_fg via muyu_x4_pset_has_fg_user(pset, thread)")
    if "sched_amp_x4_should_avoid_running(processor->cpu_id, idle_map,\n+\t\t\t\t\t    prime_mask, cls, other_fg, busy_mask, runq_count)" not in patch_text:
        raise AssertionError("sched_amp_thread_avoid_processor must pass other_fg, busy_mask, and runq_count for exact single-PREFER detection")
    if "sched_amp_x4_is_lone_fg_1t(pcore_busy_mask, runq_count, other_fg_active)" not in patch_text:
        raise AssertionError("sched_amp_x4_should_avoid_running must gate PREFER on sched_amp_x4_is_lone_fg_1t()")
    if "SCHED_AMP_X4_LONE_BUSY_MAX" in patch_text:
        raise AssertionError("overly strict busy <= 1 lone guard must be replaced by exact single-PREFER detection")


def main() -> int:
    patch_text = PATCH.read_text(encoding="utf-8")
    check_patch_invariants(patch_text)
    header_text = extract_new_file(patch_text, "osfmk/kern/sched_amp_x4_isolate.h")

    cc = os.environ.get("CC", "clang")
    with tempfile.TemporaryDirectory(prefix="muyu-x4-test-") as tmp:
        tmp_dir = Path(tmp)
        (tmp_dir / "sched_amp_x4_isolate.h").write_text(header_text, encoding="utf-8")
        exe = tmp_dir / "sched_amp_x4_isolate_host"
        cmd = [
            cc,
            "-std=c11",
            "-Wall",
            "-Wextra",
            "-Werror",
            "-Wpedantic",
            "-Wshadow",
            "-Wconversion",
            "-Wsign-conversion",
            "-fsanitize=address,undefined",
            "-fno-omit-frame-pointer",
            "-fno-sanitize-recover=all",
            "-g",
            "-O1",
            "-I",
            str(tmp_dir),
            str(HOST_TEST_C),
            "-o",
            str(exe),
        ]
        subprocess.run(cmd, check=True)
        subprocess.run([str(exe)], check=True)
    return 0


if __name__ == "__main__":
    sys.exit(main())
