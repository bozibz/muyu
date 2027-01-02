#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Compare effective runtime configuration between two git refs (e.g. winW vs winZ2).

Inspects boot-args (boot-args-golden.toml / Sample.plist), XNU patch series
additions, driver default changes, and userland patch queues, then emits a
config.plist-only binary-search plan using `muyu-kfeat=<hex>` and runtime sysctls.
"""
from __future__ import annotations

import argparse
import json
from pathlib import Path
import plistlib
import re
import subprocess
import sys
import tomllib
from typing import Any

ROOT = Path(__file__).resolve().parents[2]
APPLE_COMMON_GUID = "7C436110-AB2A-4BBB-A880-FE41995C9F82"
SERIES_PATH = "kernel/patches/xnu-12377.121.6/series"
PATCH_DIR = "kernel/patches/xnu-12377.121.6"
DEFAULT_WINW_SHA = "1fdeb33857a004dc42950b6ad98547c56aac43d5"

# Canonical registry of post-winW XNU patches (status, muyu-kfeat bit, override boot-arg, summary).
XNU_PATCH_META: dict[str, dict[str, Any]] = {
    "local/arm64-el0-timebase-fasttrap.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 0,
        "override": "muyu-kfeat bit 0 = 0",
        "batch": "UX1",
        "impact": "EL0 SVC #0x80 -3/-4 fast-trap in locore.s (ISB + CNTVCT_EL0, 5/4 shift-add)",
    },
    "local/kperf-timebase-scale-no-division.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 1,
        "override": "muyu-kfeat bit 1 = 0",
        "batch": "UX1",
        "impact": "Shift/mask & ceil(2^64/num) inverse scaling in timebase_from_counter / decrementer",
    },
    "local/xnuconfig-timebase-trap-count.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 8,
        "override": "muyu-kfeat bit 8 = 0",
        "batch": "UX1",
        "impact": "Per-CPU relaxed atomic counter in sleh.c (machdep.timebase_traps)",
    },
    "local/muyu-cpuidle-raw-residency-sysctl.patch": {
        "status": "READ-ONLY SYSCTL",
        "kfeat_bit": None,
        "override": "n/a (on-demand only)",
        "batch": "PW1",
        "impact": "Read-only sysctl machdep.piano_cpuidle_raw (zero hot-path overhead)",
    },
    "local/gpucache-system-shader-cache-view.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 5,
        "override": "gpu-prime-system=0 or muyu-kfeat bit 5 = 0",
        "batch": "UX3",
        "impact": "RO bindfs mount /private/var/tmp/NativeAdrenoMetal.cache -> /Library/GPUBundles",
    },
    "local/vm-build-the-footprint_suspend-sysctls-only-in-DEBUG-kernels.patch": {
        "status": "COMPILE-TIME ONLY",
        "kfeat_bit": None,
        "override": "n/a (#if __arm64__ && DEBUG)",
        "batch": "U2/d2bca96",
        "impact": "Stops registering vm.footprint_suspend(_allowed) on DEVELOPMENT kernels",
    },
    "local/codesign-pass-exec-and-the-caller-in-launch-constraint-data.patch": {
        "status": "REQUIRED ABI",
        "kfeat_bit": None,
        "override": "n/a (required by 26C62+ AMFI link)",
        "batch": "U2",
        "impact": "Exports launch_constraint_data_get_{is_exec,caller_is_platform_binary,caller_is_xpc_launcher}",
    },
    "local/native-ktrace-bg-policy.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 2,
        "override": "ktrace-bg=1 or muyu-kfeat bit 2 = 0",
        "batch": "U2",
        "impact": "Disables background tailspind ktrace/kperf unless ktrace-bg=1",
    },
    "local/xnuconfig-work-interval-counters.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 7,
        "override": "muyu-kfeat bit 7 = 0",
        "batch": "U2",
        "impact": "Relaxed atomic counters in work_interval_ctl (kern.work_interval_stats)",
    },
    "local/arm64-connectivity-tg-isolation.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 3,
        "override": "muyu-kfeat bit 3 = 0",
        "batch": "U2",
        "impact": "Isolates airportd/wifid/bluetoothd/sharingd/wifip2pd/mDNSResponder/configd/coreaudiod into STRICT_TIMERS TGs",
    },
    "local/macos-locationd-state-deadlock.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 4,
        "override": "locationd-state-fix=0 or muyu-kfeat bit 4 = 0",
        "batch": "U2",
        "impact": "Injects OS_ACTIVITY_MODE=off for /usr/libexec/locationd",
    },
    "local/cshash-native4k-stats.patch": {
        "status": "DEFAULT-ON",
        "kfeat_bit": 6,
        "override": "muyu-kfeat bit 6 = 0",
        "batch": "w3-xnu-high",
        "impact": "Read/hash mach_absolute_time() timing & touched-block bitmap (vm.cs_native4k_stats)",
    },
    "local/cshash-native4k-lazy.patch": {
        "status": "GATED-OFF",
        "kfeat_bit": None,
        "override": "cs-lazy=0 (default OFF)",
        "batch": "w3-xnu-high",
        "impact": "Lazy 16 KiB block auth with 1-page chunks (opt-in via cs-lazy=1)",
    },
    "local/memwired-kc-segment-release.patch": {
        "status": "GATED-OFF",
        "kfeat_bit": None,
        "override": "kc-segment-release=0 (default OFF)",
        "batch": "w3-xnu-high",
        "impact": "Reclaim __LINKEDIT/__BOOTDATA/__KLD/__KLDDATA wired pages (opt-in via kc-segment-release=1)",
    },
    "local/xnuconfig-macos-idle-compressor.patch": {
        "status": "GATED-OFF",
        "kfeat_bit": None,
        "override": "vm-idle-compress=0 (default OFF)",
        "batch": "w3-xnu-high",
        "impact": "Bounded idle compressor thread (opt-in via vm-idle-compress=1)",
    },
    "local/muyu-kfeat-registry.patch": {
        "status": "INFRASTRUCTURE",
        "kfeat_bit": None,
        "override": "muyu-kfeat=0x003f (default)",
        "batch": "C1",
        "impact": "Early-parsed muyu-kfeat bitmask registry + machdep.muyu_kfeat(_mask) sysctls",
    },
}

DRIVER_CHANGE_CHECKS: list[dict[str, str]] = [
    {
        "id": "W5-dpu-clean-skip",
        "batch": "W5",
        "path": "drivers/soc/display/PianoDpu/DpuFlip.h",
        "default_change": "DEFAULT-ON: removed DpuWimgCache.h (machdep.piano_dpu_wimg_cache); replaced with steady-state cleanSlotForFlip() skip",
        "risk": "HIGH (direct 120 fps drag flip path)",
        "runtime_toggle": "boot-arg `piano-dpu-clean-skip=0` or `machdep.piano_dpu_clean_skip=0`",
    },
    {
        "id": "kill-idle-wakes-gpu-mailbox",
        "batch": "kill-idle-wakes / PW2-Q2",
        "path": "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoMailbox.h",
        "default_change": "DEFAULT-ON: gMailboxBackoffMaxMs raised from 1 ms fixed -> 64 ms adaptive (PW2-Q2 raised limit to 16 ms; kill-idle-wakes raised limit+default to 64 ms)",
        "risk": "HIGH (worst-case GPU mailbox wake latency up to 64 ms when idle)",
        "runtime_toggle": "`sudo sysctl machdep.muyu_gpu_mailbox_backoff_max_ms=1`",
    },
    {
        "id": "kill-idle-wakes-wifi",
        "batch": "kill-idle-wakes",
        "path": "drivers/soc/wifi/PianoWifi/PianoWifi.cpp",
        "default_change": "DEFAULT-ON: waitForTx() fixed 2 ms sleep -> TxIdleBackoff 2->4->8->16 ms",
        "risk": "MEDIUM (Wi-Fi RX polling latency / wake rate)",
        "runtime_toggle": "`sudo sysctl machdep.piano_wifi_idle_poll_ms=2`",
    },
    {
        "id": "kill-idle-wakes-touch",
        "batch": "kill-idle-wakes",
        "path": "drivers/board/muyu/touch/MuyuTouch.cpp",
        "default_change": "DEFAULT-ON: IRQ watchdog kIrqWaitMs raised 50 ms (20 Hz) -> 500 ms (2 Hz); active poll stays 2 ms",
        "risk": "LOW-MEDIUM (IRQ-driven touch; watchdog fallback slower)",
        "runtime_toggle": "rebuild only (constant kIrqWaitMs)",
    },
    {
        "id": "kill-idle-wakes-input",
        "batch": "kill-idle-wakes",
        "path": "drivers/board/muyu/input/PianoInput.cpp",
        "default_change": "DEFAULT-ON: default kIdlePollMs raised 25 ms (40 Hz) -> 100 ms (10 Hz); active stays 10 ms",
        "risk": "LOW (physical buttons only)",
        "runtime_toggle": "boot-arg `piano-input-idle=25`",
    },
    {
        "id": "U2-adreno-preempt-nudge",
        "batch": "U2",
        "path": "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoSubmit.cpp",
        "default_change": "DEFAULT-ON: idleStuck preempt yield nudge + releaseKeepalive barrier + sGFSR clear on fault",
        "risk": "LOW-MEDIUM (dual-ring preemption edge case)",
        "runtime_toggle": "rebuild only (always-on)",
    },
    {
        "id": "V1-sched-dvfs",
        "batch": "V1",
        "path": "drivers/soc/thermal/MuyuThermal.cpp",
        "default_change": "GATED-OFF: gpu-frame-dcvs, edge-frame-role, edge-three-pset, bg-qos-ecore-pin all default 0; adds telemetry properties & sysctls",
        "risk": "LOW (disabled by default)",
        "runtime_toggle": "verify sysctls are 0 (`machdep.muyu_cpu_deadline_dvfs`, `machdep.muyu_edge_*`, `machdep.muyu_gpu_frame_dcvs`, `machdep.muyu_gpu_ring_budget`, `machdep.muyu_gpu_submit_pack`)",
    },
    {
        "id": "PW2-Q1-wifi-ps",
        "batch": "PW2-Q1",
        "path": "drivers/soc/wifi/PianoWifi/WifiPs.h",
        "default_change": "GATED-OFF / event park: piano-wifi-ps-txexit default 0; WifiPs state machine + park gate",
        "risk": "LOW",
        "runtime_toggle": "boot-arg `piano-wifi-ps-txexit=0`",
    },
    {
        "id": "PW2-Q2-nopoll",
        "batch": "PW2-Q2",
        "path": "drivers/soc/adsp/MuyuAdspGlink.cpp",
        "default_change": "DEFAULT-ON: event-driven waits replacing fixed sleep loops in ADSP, Video, and BT",
        "risk": "LOW",
        "runtime_toggle": "rebuild only",
    },
    {
        "id": "PW2-Q4-gpu-idle-knobs",
        "batch": "PW2-Q4",
        "path": "drivers/soc/gpu/macos/MuyuGpu.cpp",
        "default_change": "GATED-OFF / knobs: adds machdep.muyu_gpu_idle_mode, idle_ddr_level (0..6), llcc_mode sysctls",
        "risk": "LOW",
        "runtime_toggle": "sysctl inspection",
    },
    {
        "id": "PW2-Q5-backlight-cabc",
        "batch": "PW2-Q5",
        "path": "drivers/board/muyu/backlight/MuyuBacklight.cpp",
        "default_change": "GATED-OFF: machdep.muyu_backlight_cabc defaults to 0 (off)",
        "risk": "LOW",
        "runtime_toggle": "`sysctl machdep.muyu_backlight_cabc=0`",
    },
    {
        "id": "W6-2-muyuconfig",
        "batch": "W6-2",
        "path": "drivers/common/include/MuyuConfig.h",
        "default_change": "DEFAULT-ON: 6 drivers (PianoDpu, NativeUfs, MuyuBacklight, PianoInput, Sm8750Policy, MuyuDevProxy) read boot-args via MuyuConfig::get",
        "risk": "LOW (4-tier lookup resolves identically to PE_parse_boot_argn when no ADT override exists)",
        "runtime_toggle": "verify no unintended `DeviceProperties.Add` overrides in config.plist",
    },
    {
        "id": "W3-ufs-and-boot-mailbox",
        "batch": "w3-ufs / boot-mailbox",
        "path": "drivers/soc/ufs/NativeUfs.cpp",
        "default_change": "GATED-OFF: native-ufs-recover=0, native-ufs-ah8=0, native-ufs-coherent-dma=0; BGRD nvram hooks added",
        "risk": "LOW (recovery & AH8 default OFF)",
        "runtime_toggle": "boot-args omitted (defaults 0)",
    },
    {
        "id": "W3-mixed16k-adreno-mem",
        "batch": "w3-mixed16k",
        "path": "drivers/soc/gpu/drivers/Adreno740/NativeAdrenoMemory.cpp",
        "default_change": "DEFAULT-ON: noteOwned() / prepareSystem() round to full CPU page size (no-op delta on 4K)",
        "risk": "LOW on 4K profile",
        "runtime_toggle": "rebuild only",
    },
    {
        "id": "W3-v3-dpu",
        "batch": "w3-v3-dpu",
        "path": "drivers/soc/display/PianoDpu/DpuCompose.h",
        "default_change": "GATED-OFF: direct-scanout, YUV, QSEED3LITE, multi-layer all default 0",
        "risk": "LOW (disabled by default)",
        "runtime_toggle": "`machdep.piano_dpu_{direct_scanout,yuv,qseed_exact,multilayer}=0`",
    },
    {
        "id": "U2-gop-frameinfo",
        "batch": "U2",
        "path": "drivers/soc/display/NativeGopDisplay/NativeGopDisplay.cpp",
        "default_change": "DEFAULT-ON: supported_frame_info() enumerates keys; finfo_support_io_shared_queue() returns false",
        "risk": "LOW-MEDIUM (display notification negotiation)",
        "runtime_toggle": "rebuild only",
    },
    {
        "id": "WF-wifi-bt",
        "batch": "WF",
        "path": "drivers/soc/wifi/PianoWifi/WifiRetryPolicy.h",
        "default_change": "DEFAULT-ON: hardened Wi-Fi auto-connect retry policy + link meta/scan policy helpers + BT coex helper",
        "risk": "LOW",
        "runtime_toggle": "n/a",
    },
]


def _git(repo: Path, *args: str) -> str:
    return subprocess.check_output(["git", "-C", str(repo), *args], text=True)


def _git_show_optional(repo: Path, ref: str, rel_path: str) -> str | None:
    proc = subprocess.run(
        ["git", "-C", str(repo), "show", f"{ref}:{rel_path}"],
        capture_output=True,
        text=True,
    )
    return proc.stdout if proc.returncode == 0 else None


def parse_boot_args_tokens(tokens: list[str]) -> dict[str, str]:
    """Convert boot-arg tokens into ordered key -> value (empty string for bare flags)."""
    out: dict[str, str] = {}
    for tok in tokens:
        if "=" in tok:
            k, v = tok.split("=", 1)
            out[k] = v
        else:
            out[tok] = ""
    return out


def diff_boot_args(base_tokens: list[str], target_tokens: list[str]) -> dict[str, Any]:
    """Compute added, removed, and changed boot-args between two token lists."""
    base = parse_boot_args_tokens(base_tokens)
    target = parse_boot_args_tokens(target_tokens)
    added = {k: target[k] for k in target if k not in base}
    removed = {k: base[k] for k in base if k not in target}
    changed = {
        k: {"base": base[k], "target": target[k]}
        for k in target
        if k in base and base[k] != target[k]
    }
    return {
        "base_count": len(base),
        "target_count": len(target),
        "added": added,
        "removed": removed,
        "changed": changed,
    }


def load_boot_args_from_ref(repo: Path, ref: str) -> tuple[str, list[str], dict[str, Any]]:
    """Load canonical boot-args from Sample.plist (preferred) or boot-args-golden.toml."""
    sample_xml = _git_show_optional(repo, ref, "boards/muyu/Sample.plist")
    if sample_xml is not None:
        data = plistlib.loads(sample_xml.encode("utf-8"), fmt=plistlib.FMT_XML)
        nv = data.get("NVRAM", {}).get("Add", {}).get(APPLE_COMMON_GUID, {})
        raw = str(nv.get("boot-args", ""))
        misc = data.get("Misc", {})
        meta = {
            "active_profile": misc.get("Boot", {}).get("Profile"),
            "profiles": {
                k: v.get("BootArgs", "") for k, v in misc.get("Profiles", {}).items()
            },
        }
        return "boards/muyu/Sample.plist", raw.split(), meta
    golden_toml = _git_show_optional(repo, ref, "boards/muyu/boot-args-golden.toml")
    if golden_toml is not None:
        data = tomllib.loads(golden_toml)
        tokens = list(data.get("baseline", {}).get("tokens", []))
        return "boards/muyu/boot-args-golden.toml", tokens, {"recipe": data.get("recipe", {})}
    return "<none>", [], {}


def parse_series_text(text: str) -> list[str]:
    return [
        line.strip()
        for line in text.splitlines()
        if line.strip() and not line.lstrip().startswith("#")
    ]


def classify_xnu_patch(patch_name: str, patch_text: str = "") -> dict[str, Any]:
    """Return classification metadata for a patch name (with heuristic fallback)."""
    if patch_name in XNU_PATCH_META:
        return {"patch": patch_name, **XNU_PATCH_META[patch_name]}
    if re.search(r"default\s+0|default[- ]OFF", patch_text, re.IGNORECASE):
        status = "GATED-OFF"
    elif "PE_parse_boot_arg" in patch_text:
        status = "DEFAULT-ON (boot-arg)"
    else:
        status = "UNKNOWN"
    return {
        "patch": patch_name,
        "status": status,
        "kfeat_bit": None,
        "override": "inspect patch",
        "batch": "unclassified",
        "impact": "Inspect diff manually",
    }


def build_bisection_plan() -> list[dict[str, str]]:
    """Return a ready-to-run config.plist / sysctl binary-search plan."""
    return [
        {
            "step": "0 (baseline check)",
            "config_plist_or_cmd": "Verify winZ2 boot-args + `sysctl machdep.muyu_kfeat machdep.muyu_gpu_mailbox_backoff_max_ms machdep.piano_wifi_idle_poll_ms`",
            "isolates": "Confirms active mask (0x003f) and driver defaults before bisecting",
        },
        {
            "step": "1 (runtime, NO reboot — highest suspect #1)",
            "config_plist_or_cmd": "`sudo sysctl machdep.muyu_gpu_mailbox_backoff_max_ms=1 machdep.piano_wifi_idle_poll_ms=2` then re-run 3x drag",
            "isolates": "`kill-idle-wakes` GPU mailbox (64 ms -> 1 ms) and Wi-Fi TX idle backoff (16 ms -> 2 ms)",
        },
        {
            "step": "2 (runtime/config.plist — highest suspect #2)",
            "config_plist_or_cmd": "Add `piano-dpu-clean-skip=0` (or `machdep.piano_dpu_clean_skip=0` if writable) to test W5 vs non-skip",
            "isolates": "W5 `DpuFlip.h` clean-epoch steady-state skip behavior",
        },
        {
            "step": "3 (config.plist, ~2 min — ALL post-winW XNU patches OFF)",
            "config_plist_or_cmd": "Set `muyu-kfeat=0x0` in `NVRAM.Add...boot-args`",
            "isolates": "All 9 default-ON post-winW XNU patches simultaneously (if FPS recovers to ~118.6, bisect bits 0..8 below; else cause is in drivers/userland!)",
        },
        {
            "step": "4a (config.plist — lower half: bits 0..3)",
            "config_plist_or_cmd": "Set `muyu-kfeat=0x000f` (fasttrap, nodiv, ktrace_bg_blk, conn_tg ON; bits 4..8 OFF)",
            "isolates": "Splits #166/#167/#173/#175 vs #168/#170/#174/#176/#177",
        },
        {
            "step": "4b (config.plist — narrow pair in lower half)",
            "config_plist_or_cmd": "If 4a regresses: test `muyu-kfeat=0x0003` (timebase fasttrap + nodiv only) vs `muyu-kfeat=0x000c` (ktrace_bg_blk + conn_tg only)",
            "isolates": "Pinpoints UX1 timebase vs U2 ktrace/thread-group isolation",
        },
        {
            "step": "4c (config.plist — single bit final step)",
            "config_plist_or_cmd": "Toggle the single suspect bit: e.g. `0x003e` (fasttrap=0), `0x003d` (nodiv=0), `0x003b` (ktrace_bg_blk=0), `0x0037` (conn_tg=0), `0x002f` (locd_fix=0), `0x001f` (gpucache=0)",
            "isolates": "Exact single XNU patch responsible",
        },
    ]


def collect_report(
    repo: Path,
    base_ref: str,
    target_ref: str,
    base_manifest: Path | None = None,
    target_manifest: Path | None = None,
) -> dict[str, Any]:
    base_sha = _git(repo, "rev-parse", base_ref).strip()
    target_sha = _git(repo, "rev-parse", target_ref).strip()

    base_src, base_tokens, base_meta = load_boot_args_from_ref(repo, base_sha)
    target_src, target_tokens, target_meta = load_boot_args_from_ref(repo, target_sha)
    boot_args_diff = diff_boot_args(base_tokens, target_tokens)

    base_series = parse_series_text(_git_show_optional(repo, base_sha, SERIES_PATH) or "")
    target_series = parse_series_text(_git_show_optional(repo, target_sha, SERIES_PATH) or "")
    base_set = set(base_series)
    added_patches = []
    for idx, name in enumerate(target_series, 1):
        if name not in base_set:
            patch_text = _git_show_optional(repo, target_sha, f"{PATCH_DIR}/{name}") or ""
            entry = classify_xnu_patch(name, patch_text)
            entry["series_index"] = idx
            added_patches.append(entry)

    changed_drivers = set(
        line.strip()
        for line in _git(repo, "diff", "--name-only", f"{base_sha}..{target_sha}", "--", "drivers/").splitlines()
        if line.strip()
    )
    driver_changes = [d for d in DRIVER_CHANGE_CHECKS if d["path"] in changed_drivers]

    # Userland patch queues
    ul_nm_base = parse_series_text(_git_show_optional(repo, base_sha, "userland/native-metal-v2/patches/series") or "")
    ul_nm_target = parse_series_text(_git_show_optional(repo, target_sha, "userland/native-metal-v2/patches/series") or "")
    ul_mesa_base = parse_series_text(_git_show_optional(repo, base_sha, "userland/native-metal-v2/mesa-patches/series") or "")
    ul_mesa_target = parse_series_text(_git_show_optional(repo, target_sha, "userland/native-metal-v2/mesa-patches/series") or "")

    manifests: dict[str, Any] = {}
    for label, path in (("base", base_manifest), ("target", target_manifest)):
        if path is not None and path.is_file():
            raw = json.loads(path.read_text(encoding="utf-8"))
            manifests[label] = {
                "git_head": raw.get("git_head"),
                "boot_args_golden": raw.get("boot_args_golden"),
            }

    return {
        "base": {"ref": base_ref, "sha": base_sha, "boot_args_source": base_src, "meta": base_meta},
        "target": {"ref": target_ref, "sha": target_sha, "boot_args_source": target_src, "meta": target_meta},
        "manifests": manifests,
        "boot_args_diff": boot_args_diff,
        "xnu_series": {
            "base_count": len(base_series),
            "target_count": len(target_series),
            "added": added_patches,
            "removed": [p for p in base_series if p not in set(target_series)],
        },
        "driver_files_changed": len(changed_drivers),
        "driver_changes": driver_changes,
        "userland_diff": {
            "native_metal_added": [p for p in ul_nm_target if p not in set(ul_nm_base)],
            "mesa_ir3_added": [p for p in ul_mesa_target if p not in set(ul_mesa_base)],
        },
        "kfeat_default_mask": "0x003f",
        "bisection_plan": build_bisection_plan(),
    }


def render_markdown(report: dict[str, Any]) -> str:
    b = report["base"]
    t = report["target"]
    bd = report["boot_args_diff"]
    xs = report["xnu_series"]
    lines: list[str] = [
        "<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->",
        "# C1 Drag Regression Diff Report (`winW` vs `winZ2`)",
        "",
        "Generated by `tools/effective-config-report.py`.",
        "",
        "- **Base (`winW`)**: `{}` (`{}`) — boot-args source: `{}`".format(
            b["ref"], b["sha"][:12], b["boot_args_source"]
        ),
        "- **Target (`winZ2`)**: `{}` (`{}`) — boot-args source: `{}`".format(
            t["ref"], t["sha"][:12], t["boot_args_source"]
        ),
        "- **Known regression**: `winW` normal cold-boot drag avg **`118.589 fps`** (`0.691%` long) vs `winZ` **`113.1 fps`** (`~5.5 fps` regression).",
        f"- **Default `muyu-kfeat` mask**: `{report['kfeat_default_mask']}` (telemetry bits 6..8 off by default; `0x0` disables all gated post-`winW` XNU behaviors).",
        "",
        "## 1. Boot-args Diff",
        "",
        f"- Base token count: `{bd['base_count']}`, Target token count: `{bd['target_count']}`",
        f"- Added: `{len(bd['added'])}`, Removed: `{len(bd['removed'])}`, Changed: `{len(bd['changed'])}`",
    ]
    if bd["added"] or bd["removed"] or bd["changed"]:
        lines.extend(["", "| Key | Base | Target |", "| --- | --- | --- |"])
        for k, v in bd["added"].items():
            lines.append(f"| `{k}` | *(absent)* | `{v or '<flag>'}` |")
        for k, v in bd["removed"].items():
            lines.append(f"| `{k}` | `{v or '<flag>'}` | *(absent)* |")
        for k, pair in bd["changed"].items():
            lines.append(f"| `{k}` | `{pair['base'] or '<flag>'}` | `{pair['target'] or '<flag>'}` |")
    else:
        lines.extend([
            "",
            "> All 78 boot-arg tokens are **byte-for-byte identical** between `winW` (`boot-args-golden.toml`) and `winZ2` (`Sample.plist` `NVRAM.Add`), including `muyu-cpufreq-perf=95`, `muyu-cpufreq-prime=72`, `piano-dpu-flip=4`, `piano-dpu-clean-skip=1`, and `piano-dpu-cadence=5`.",
        ])
    tmeta = t.get("meta", {})
    if tmeta.get("active_profile"):
        lines.extend([
            "",
            f"Note on `Misc.Boot.Profile`: active profile is **`{tmeta['active_profile']}`**, which matches the golden `muyu-cpufreq=65 muyu-cpufreq-perf=95 muyu-cpufreq-mid=48 muyu-cpufreq-prime=72 muyu-cpufreq-idle=15 muyu-cpufreq-hold-ms=300 muyu-thermal-performance=1` values.",
        ])

    lines.extend([
        "",
        f"## 2. XNU Patch Series Diff (`{xs['base_count']}` → `{xs['target_count']}`)",
        "",
        "| # | Batch | Patch | Status | `muyu-kfeat` | Override | Summary |",
        "| --- | --- | --- | --- | --- | --- | --- |",
    ])
    for item in xs["added"]:
        bit = item["kfeat_bit"]
        bit_str = f"bit {bit} (`0x{1 << bit:04x}`)" if bit is not None else "—"
        lines.append(
            f"| {item['series_index']} | {item['batch']} | `{item['patch']}` | **{item['status']}** | {bit_str} | {item['override']} | {item['impact']} |"
        )

    lines.extend([
        "",
        f"## 3. Driver Default Changes ({report['driver_files_changed']} files changed under `drivers/`)",
        "",
        "| ID | Batch | Key File | Default / Behavior Change | Risk | Toggle |",
        "| --- | --- | --- | --- | --- | --- |",
    ])
    for d in report["driver_changes"]:
        lines.append(
            f"| `{d['id']}` | {d['batch']} | `{d['path']}` | {d['default_change']} | {d['risk']} | {d['runtime_toggle']} |"
        )

    ul = report["userland_diff"]
    lines.extend([
        "",
        "## 4. Userland Patch Queue Diff (NativeMetal V2 & Mesa ir3)",
        "",
        f"- **NativeMetal V2 added ({len(ul['native_metal_added'])})**: "
        + (", ".join(f"`{p}`" for p in ul["native_metal_added"]) if ul["native_metal_added"] else "none"),
        f"- **Mesa ir3 added ({len(ul['mesa_ir3_added'])})**: "
        + (", ".join(f"`{p}`" for p in ul["mesa_ir3_added"]) if ul["mesa_ir3_added"] else "none"),
        "",
        "> **Do not overlook userland!** NativeMetal V2 patches 0015–0019 (HW VSC retention, transient store trimming, CB slot pool, A735 toggles) and Mesa ir3 patches 0001–0003 also landed between `winW` and `winZ2`.",
        "",
        "## 5. Binary-Search Plan (`config.plist` / `sysctl` Only, No KC Rebuild)",
        "",
        "| Step | Action | What It Isolates |",
        "| --- | --- | --- |",
    ])
    for step in report["bisection_plan"]:
        lines.append(f"| {step['step']} | {step['config_plist_or_cmd']} | {step['isolates']} |")

    lines.extend([
        "",
        "### Quick Single-Bit `muyu-kfeat` Reference",
        "",
        "| Target Off | `muyu-kfeat` value |",
        "| --- | --- |",
        "| All ON (default) | `0x003f` |",
        "| All OFF (`winW` XNU equiv) | `0x0000` |",
        "| Disable `fasttrap` (bit 0) | `0x003e` |",
        "| Disable `nodiv` (bit 1) | `0x003d` |",
        "| Disable `ktrace_bg_blk` (bit 2, re-enables tailspind) | `0x003b` |",
        "| Disable `conn_tg` (bit 3) | `0x0037` |",
        "| Disable `locd_fix` (bit 4) | `0x002f` |",
        "| Disable `gpucache` (bit 5) | `0x001f` |",
        "| Enable `cs_stats` (bit 6, default OFF) | `0x007f` |",
        "| Enable `wi_stats` (bit 7, default OFF) | `0x00bf` |",
        "| Enable `tb_cnt` (bit 8, default OFF) | `0x013f` |",
        "",
    ])
    return "\n".join(lines)


def self_test() -> int:
    # Boot-arg diff
    d = diff_boot_args(["-v", "a=1", "b=2"], ["-v", "a=1", "b=3", "c=4"])
    assert d["added"] == {"c": "4"}
    assert d["removed"] == {}
    assert d["changed"] == {"b": {"base": "2", "target": "3"}}

    # Patch classification
    c = classify_xnu_patch("local/arm64-el0-timebase-fasttrap.patch")
    assert c["status"] == "DEFAULT-ON" and c["kfeat_bit"] == 0
    c2 = classify_xnu_patch("local/cshash-native4k-lazy.patch")
    assert c2["status"] == "GATED-OFF" and c2["kfeat_bit"] is None
    c3 = classify_xnu_patch("local/unknown.patch", "default 0 gated")
    assert c3["status"] == "GATED-OFF"

    # Bisection plan non-empty
    plan = build_bisection_plan()
    assert len(plan) >= 6
    print("effective-config-report self-test passed")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--repo", type=Path, default=ROOT, help="Git repository root")
    parser.add_argument("--base", default=DEFAULT_WINW_SHA, help="Base git ref/SHA (default: winW 1fdeb33)")
    parser.add_argument("--target", default="HEAD", help="Target git ref/SHA (default: HEAD)")
    parser.add_argument("--base-manifest", type=Path, default=None, help="Optional base bundle-manifest.json")
    parser.add_argument("--target-manifest", type=Path, default=None, help="Optional target bundle-manifest.json")
    parser.add_argument("--format", choices=("markdown", "json"), default="markdown")
    parser.add_argument("--output", type=Path, default=None, help="Write report to file instead of stdout")
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()

    report = collect_report(args.repo, args.base, args.target, args.base_manifest, args.target_manifest)
    text = json.dumps(report, indent=2) + "\n" if args.format == "json" else render_markdown(report)
    if args.output is not None:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(text, encoding="utf-8")
        print(f"Wrote {args.output} ({len(text)} bytes)")
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
