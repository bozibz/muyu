#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Extract sched_edge_mcore_policy.h from the tri-cluster XNU patch and run ASan/UBSan host tests."""
from __future__ import annotations

import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PATCH = ROOT / "kernel/patches/xnu-12377.121.6/local/muyu-sm8635-tricluster-mcore-edge.patch"
DTS = ROOT / "boards/muyu/muyu.dts"
ADT_PATCH = ROOT / "boot/patches/adt-tricluster-mcore.patch"
HOST_TEST_C = ROOT / "tests/kernel/sched_edge_mcore_host.c"


def extract_new_file(patch_text: str, rel_path: str) -> str:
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
        if line.startswith("+") or line.startswith(" "):
            out.append(line[1:])
        elif line.startswith("\\"):
            continue
    if not out:
        raise AssertionError(f"extracted empty file for {rel_path}")
    return "\n".join(out) + "\n"


def check_invariants(patch_text: str) -> None:
    for required in (
        "#define MAX_CPU_CLUSTERS               3",
        "#define HAS_MCORE                      1",
        "-#define CONFIG_SCHED_EDGE_OPT_OUT      1",
        "cpu->cluster_type == CLUSTER_TYPE_M",
        "cdp->cpu_cluster_type == CLUSTER_TYPE_M",
        "bit_count(m_node->pset_map) > 1",
        "sched_edge_mcore_apply_tg_defaults(",
    ):
        if required not in patch_text:
            raise AssertionError(f"missing required tri-cluster invariant {required!r} in {PATCH}")

    dts_text = DTS.read_text(encoding="utf-8")
    for cpu in ("cpu0", "cpu1", "cpu2"):
        if f'&{cpu} {{ unixnu,cluster-type = "E"; }};' not in dts_text:
            raise AssertionError(f"{DTS}: {cpu} must have cluster-type E")
    for cpu in ("cpu3", "cpu4", "cpu5", "cpu6"):
        if f'&{cpu} {{ unixnu,cluster-type = "M"; }};' not in dts_text:
            raise AssertionError(f"{DTS}: {cpu} must have cluster-type M")
    if '&cpu7 { unixnu,cluster-type = "P"; };' not in dts_text:
        raise AssertionError(f"{DTS}: cpu7 must have cluster-type P")

    adt_text = ADT_PATCH.read_text(encoding="utf-8")
    if "['E'], ['M'], ['P']" not in adt_text:
        raise AssertionError(f"{ADT_PATCH}: must allow E, M, P cluster types")


def main() -> int:
    patch_text = PATCH.read_text(encoding="utf-8")
    check_invariants(patch_text)
    header_text = extract_new_file(patch_text, "osfmk/kern/sched_edge_mcore_policy.h")

    cc = os.environ.get("CC", "clang")
    with tempfile.TemporaryDirectory(prefix="muyu-mcore-test-") as tmp:
        tmp_dir = Path(tmp)
        x4 = PATCH.with_name("muyu-sm8635-sched-edge-x4-isolate.patch")
        x4_header = extract_new_file(x4.read_text(), "osfmk/kern/sched_edge_x4.h")
        (tmp_dir / "kern").mkdir()
        (tmp_dir / "kern/sched_edge_mcore_policy.h").write_text(header_text)
        (tmp_dir / "kern/sched_edge_x4.h").write_text(x4_header)
        exe = tmp_dir / "sched_edge_mcore_host"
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
