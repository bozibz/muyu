#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""SM8635 (muyu / Xiaomi Pad 7 Pro) 9-item hardware truth dumper and parser.

Captures and/or parses all 9 SM8635 (muyu) hardware unknowns from either a live
Android/adb tablet (`--adb`) or offline dumped FDT/sysfs/dmesg/vendor trees into
a structured JSON + Markdown report:

  1. video-codec@aa00000 dma-coherent property & VPU30 caps
  2. Adreno A735 shader_processors / chip-id / RTU fuse / SMMU PRR / 4-ring /
     LLCC (qcom,llcc-v50) CPUSS/GPU/GPUHTW/MMUHWT/WRCACHE SCIDs
  3. Candidate 126 KiB DRAM hole for piano-panic-record=
     (strictly non-overlapping with ramoops@a7000000 & all reserved-memory)
  4. QSH sensor list checking for "rgb" / CCT channel (True Tone eligibility)
  5. CSOT O81 panel INTF_AVR_CONTROL / VFP 30 Hz & minimum visible backlight floor
  6. Camera DT nodes (S5KJN1SQ03, OV32D40, GT9764, CAMCC, CSIPHY1/4, VFE_LITE, SMMU SIDs)
  7. USB3 + 2-lane DP QMP Combo PHY & HBR3 / WCD9395 SBU switch DT nodes
  8. Xiaomi Focus Pen NT36532 / PMIC GLINK (PEN_HALL3/4, REVERSE_PEN_CHG_STATE, PEN_SOC)
  9. Hexagon CDSP (cdsp_pas, cdsp_region, q6_cdsp_dtb_region, SMMU compute CBs,
     VTCM/HMX, /vendor/dsp/cdsp/fastrpc_shell_unsigned_3)
"""
from __future__ import annotations

import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import tempfile
import shlex
import struct
import subprocess
import sys
from typing import Any

SCHEMA_VERSION = 1
UNVERIFIED_SENTINEL = "待对照 muyu 实时 FDT/厂商模块核实"

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_NOP = 4
FDT_END = 9

PANIC_RECORD_SIZE = 126 * 1024        # 0x1f800 (126 KiB)
PANIC_RECORD_ALIGN = 0x20000          # 128 KiB clean slot alignment
XNU_MAIN_WINDOW_START = 0x880000000
RAMOOPS_DEFAULT_BASE = 0xA7000000
RAMOOPS_DEFAULT_SIZE = 0x100000
RAMOOPS_PSTORE_CAP_SIZE = 0xE0000     # 896 KiB console ring (0xa7000000..0xa70e0000)
RAMOOPS_PANIC_TAIL_OFFSET = 0xE0000   # 0xa70e0000..0xa70ff800 inside reserved 1 MiB ramoops

TARGET_LLCC_SLICES = ("CPUSS", "GPU", "GPUHTW", "MMUHWT", "WRCACHE")
CLIFFS_LLCC_USECASE_TO_NAME = {
    1: "CPUSS",
    11: "GPUHTW",
    12: "GPU",
    13: "MMUHWT",
    31: "WRCACHE",
    46: "ISLAND1",
}
TARGET_PEN_PROPS = (
    "PEN_HALL3",
    "PEN_HALL4",
    "REVERSE_PEN_CHG_STATE",
    "PEN_PLACE_ERR",
    "PEN_SOC",
)
PEN_SYSFS_EXACT_MAP = {
    "PEN_HALL3": "PEN_HALL3",
    "PEN_HALL4": "PEN_HALL4",
    "PEN_PLACE_ERR": "PEN_PLACE_ERR",
    "PEN_SOC": "PEN_SOC",
    "REVERSE_PEN_CHG_STATE": "REVERSE_PEN_CHG_STATE",
}
PEN_SYSFS_FALLBACK_MAP = {
    "REVERSE_CHG_STATE": "REVERSE_PEN_CHG_STATE",
}
CDSP_SHELL_REL_PATH = "vendor/dsp/cdsp/fastrpc_shell_unsigned_3"
CDSP_SHELL_DEVICE_PATH = "/" + CDSP_SHELL_REL_PATH

_COMMENT_RE = re.compile(r"//[^\n]*|/\*.*?\*/", re.DOTALL)


# ---------------------------------------------------------------------------
# FDT binary & DTS text parsers (pure stdlib)
# ---------------------------------------------------------------------------

def parse_fdt_binary(blob: bytes) -> tuple[dict[str, dict[str, bytes]], list[tuple[int, int]]]:
    """Parse a binary Flattened Device Tree (FDT v17) into node properties and memreserves."""
    if len(blob) < 40:
        raise ValueError("FDT blob shorter than 40-byte header")
    (
        magic,
        totalsize,
        off_struct,
        off_strings,
        off_mem_rsvmap,
        _version,
        _last_comp_version,
        _boot_cpuid_phys,
        size_strings,
        size_struct,
    ) = struct.unpack_from(">10I", blob, 0)
    if magic != FDT_MAGIC:
        raise ValueError(f"Invalid FDT magic: 0x{magic:08x}")
    if (totalsize > len(blob) or off_mem_rsvmap < 40 or off_struct + size_struct > off_strings
            or off_strings + size_strings > totalsize):
        raise ValueError("Truncated or corrupt FDT section bounds")

    memreserve: list[tuple[int, int]] = []
    rsv_off = off_mem_rsvmap
    while rsv_off + 16 <= off_struct:
        addr, size = struct.unpack_from(">QQ", blob, rsv_off)
        rsv_off += 16
        if addr == 0 and size == 0:
            break
        memreserve.append((addr, size))
    else:
        raise ValueError("Unterminated FDT reservation map")

    nodes: dict[str, dict[str, bytes]] = {}
    stack: list[str] = []
    off = off_struct
    struct_end = off_struct + size_struct

    while off < struct_end:
        if off + 4 > struct_end:
            raise ValueError("Truncated FDT token")
        (tag,) = struct.unpack_from(">I", blob, off)
        off += 4
        if tag == FDT_BEGIN_NODE:
            nul = blob.index(0, off, struct_end)
            name = blob[off:nul].decode("utf-8", errors="replace")
            off = (nul + 4) & ~3
            stack.append(name)
            path = "/" + "/".join(p for p in stack if p)
            nodes.setdefault(path, {})
        elif tag == FDT_END_NODE:
            if not stack:
                raise ValueError("Unbalanced FDT_END_NODE")
            stack.pop()
        elif tag == FDT_PROP:
            if not stack or off + 8 > struct_end:
                raise ValueError("Invalid FDT property header")
            prop_len, name_off = struct.unpack_from(">II", blob, off)
            off += 8
            str_start = off_strings + name_off
            if off + prop_len > struct_end or name_off >= size_strings:
                raise ValueError("Invalid FDT property bounds")
            str_end = blob.index(0, str_start, off_strings + size_strings)
            key = blob[str_start:str_end].decode("utf-8", errors="replace")
            val = blob[off:off + prop_len]
            off = (off + prop_len + 3) & ~3
            path = "/" + "/".join(p for p in stack if p)
            nodes.setdefault(path, {})[key] = val
        elif tag == FDT_NOP:
            continue
        elif tag == FDT_END:
            if stack or "/" not in nodes:
                raise ValueError("Incomplete FDT node tree")
            return nodes, memreserve
        else:
            raise ValueError(f"Unknown FDT token tag: {tag}")

    raise ValueError("Missing FDT_END")


def _encode_dts_value(raw_val: str) -> bytes:
    """Convert a DTS property RHS expression into FDT-equivalent bytes."""
    val = raw_val.strip()
    if not val:
        return b""
    parts: list[bytes] = []
    pos = 0
    length = len(val)
    while pos < length:
        while pos < length and val[pos] in " \t\r\n,":
            pos += 1
        if pos >= length:
            break
        ch = val[pos]
        if ch == '"':
            end = pos + 1
            while end < length:
                if val[end] == "\\" and end + 1 < length:
                    end += 2
                    continue
                if val[end] == '"':
                    break
                end += 1
            s = val[pos + 1:end]
            parts.append(s.encode("utf-8") + b"\x00")
            pos = end + 1
        elif ch == "<":
            end = val.find(">", pos + 1)
            if end == -1:
                break
            inner = val[pos + 1:end]
            for tok in inner.split():
                if tok.startswith("&"):
                    # Symbolic phandle placeholder -> 0 in offline text mode
                    parts.append(struct.pack(">I", 0))
                else:
                    try:
                        num = int(tok, 0) & 0xFFFFFFFF
                        parts.append(struct.pack(">I", num))
                    except ValueError:
                        continue
            pos = end + 1
        elif ch == "[":
            end = val.find("]", pos + 1)
            if end == -1:
                break
            hex_toks = val[pos + 1:end].split()
            for tok in hex_toks:
                try:
                    parts.append(bytes([int(tok, 16) & 0xFF]))
                except ValueError:
                    continue
            pos = end + 1
        else:
            # Skip unknown token until next comma
            nxt = val.find(",", pos)
            if nxt == -1:
                break
            pos = nxt + 1
    return b"".join(parts)


def parse_dts_text(text: str) -> tuple[dict[str, dict[str, bytes]], list[tuple[int, int]]]:
    """Parse a decompiled DTS text file into the same dict format as parse_fdt_binary."""
    clean = _COMMENT_RE.sub("", text)
    memreserve: list[tuple[int, int]] = []
    for m in re.finditer(r"/memreserve/\s+(0x[0-9a-fA-F]+|\d+)\s+(0x[0-9a-fA-F]+|\d+)\s*;", clean):
        memreserve.append((int(m.group(1), 0), int(m.group(2), 0)))
    clean = re.sub(r"/dts-v1/\s*;", "", clean)
    clean = re.sub(r'/include/\s+"[^"]*"\s*;?', "", clean)
    clean = re.sub(r"/memreserve/\s+(?:0x[0-9a-fA-F]+|\d+)\s+(?:0x[0-9a-fA-F]+|\d+)\s*;", "", clean)

    nodes: dict[str, dict[str, bytes]] = {}
    stack: list[str] = []
    buf: list[str] = []
    in_str = False
    i = 0
    n = len(clean)

    while i < n:
        ch = clean[i]
        if in_str:
            buf.append(ch)
            if ch == "\\" and i + 1 < n:
                buf.append(clean[i + 1])
                i += 2
                continue
            if ch == '"':
                in_str = False
            i += 1
            continue
        if ch == '"':
            in_str = True
            buf.append(ch)
            i += 1
            continue
        if ch == "{":
            header = "".join(buf).strip()
            buf.clear()
            # Strip optional leading directives like /dts-v1/;
            if ":" in header:
                header = header.rsplit(":", 1)[1].strip()
            node_name = "" if header in ("/", "") else header
            stack.append(node_name)
            path = "/" + "/".join(p for p in stack if p)
            nodes.setdefault(path, {})
            i += 1
            continue
        if ch == "}":
            buf.clear()
            if not stack:
                raise ValueError("Unbalanced DTS close")
            stack.pop()
            # Consume optional trailing ';'
            i += 1
            while i < n and clean[i] in " \t\r\n;":
                i += 1
            continue
        if ch == ";":
            stmt = "".join(buf).strip()
            buf.clear()
            if stmt and not stmt.startswith("/") and stack:
                path = "/" + "/".join(p for p in stack if p)
                if "=" in stmt:
                    k, v = stmt.split("=", 1)
                    nodes.setdefault(path, {})[k.strip()] = _encode_dts_value(v)
                else:
                    nodes.setdefault(path, {})[stmt] = b""
            i += 1
            continue
        buf.append(ch)
        i += 1

    if stack or in_str:
        raise ValueError("Incomplete DTS")
    return nodes, memreserve


def load_fdt(path: Path) -> tuple[dict[str, dict[str, bytes]], list[tuple[int, int]]]:
    """Load either a binary FDT (.dtb / /sys/firmware/fdt) or text DTS file."""
    data = path.read_bytes()
    if len(data) >= 4 and struct.unpack_from(">I", data, 0)[0] == FDT_MAGIC:
        return parse_fdt_binary(data)
    nodes, reserved = parse_dts_text(data.decode("utf-8"))
    if not nodes:
        raise ValueError("No device tree nodes found")
    return nodes, reserved


# ---------------------------------------------------------------------------
# FDT property decoding helpers
# ---------------------------------------------------------------------------

def prop_strings(raw: bytes | None) -> list[str]:
    if not raw:
        return []
    return [s.decode("utf-8", errors="replace") for s in raw.split(b"\x00") if s]


def prop_u32_list(raw: bytes | None) -> list[int]:
    if not raw or len(raw) < 4:
        return []
    count = len(raw) // 4
    return list(struct.unpack_from(f">{count}I", raw, 0))


def prop_u64_pairs(raw: bytes | None, addr_cells: int = 2, size_cells: int = 2) -> list[tuple[int, int]]:
    cells = prop_u32_list(raw)
    stride = addr_cells + size_cells
    if stride <= 0 or len(cells) < stride:
        return []
    out: list[tuple[int, int]] = []
    for i in range(0, len(cells) - (len(cells) % stride), stride):
        addr = 0
        for c in cells[i:i + addr_cells]:
            addr = (addr << 32) | c
        size = 0
        for c in cells[i + addr_cells:i + stride]:
            size = (size << 32) | c
        out.append((addr, size))
    return out


def _parent_cells(nodes: dict[str, dict[str, bytes]], path: str) -> tuple[int, int]:
    parent = path.rsplit("/", 1)[0] or "/"
    props = nodes.get(parent, {})
    ac = prop_u32_list(props.get("#address-cells"))
    sc = prop_u32_list(props.get("#size-cells"))
    return (ac[0] if ac else 2, sc[0] if sc else 2)


def _node_status(props: dict[str, bytes]) -> str:
    st = prop_strings(props.get("status"))
    return st[0] if st else "okay"


def _find_nodes(
    nodes: dict[str, dict[str, bytes]],
    *,
    name_substrings: tuple[str, ...] = (),
    compat_substrings: tuple[str, ...] = (),
    exclude_reserved: bool = False,
) -> list[tuple[str, dict[str, bytes]]]:
    compat_matches: list[tuple[str, dict[str, bytes]]] = []
    name_matches: list[tuple[str, dict[str, bytes]]] = []
    for path, props in nodes.items():
        if exclude_reserved and path.startswith("/reserved-memory/"):
            continue
        base = path.rsplit("/", 1)[-1].lower()
        compats = [c.lower() for c in prop_strings(props.get("compatible"))]
        compat_hit = any(sub.lower() in c for sub in compat_substrings for c in compats)
        name_hit = any(sub.lower() in base for sub in name_substrings)
        if compat_hit:
            compat_matches.append((path, props))
        elif name_hit:
            name_matches.append((path, props))
    return compat_matches + name_matches


def _hex(val: int) -> str:
    return f"0x{val:x}"


# ---------------------------------------------------------------------------
# Interval arithmetic for DRAM hole finder
# ---------------------------------------------------------------------------

def merge_intervals(intervals: list[tuple[int, int]]) -> list[tuple[int, int]]:
    valid = sorted((a, b) for a, b in intervals if b > a)
    if not valid:
        return []
    merged = [valid[0]]
    for a, b in valid[1:]:
        la, lb = merged[-1]
        if a <= lb:
            merged[-1] = (la, max(lb, b))
        else:
            merged.append((a, b))
    return merged


def subtract_intervals(
    banks: list[tuple[int, int]],
    reserved: list[tuple[int, int]],
) -> list[tuple[int, int]]:
    free = merge_intervals(banks)
    res = merge_intervals(reserved)
    for ra, rb in res:
        nxt: list[tuple[int, int]] = []
        for fa, fb in free:
            if rb <= fa or ra >= fb:
                nxt.append((fa, fb))
            else:
                if fa < ra:
                    nxt.append((fa, ra))
                if rb < fb:
                    nxt.append((rb, fb))
        free = nxt
    return free


def intervals_overlap(a: tuple[int, int], b: tuple[int, int]) -> bool:
    return max(a[0], b[0]) < min(a[1], b[1])


# ---------------------------------------------------------------------------
# Sysfs / dump directory loader
# ---------------------------------------------------------------------------

def load_sysfs_dump(dump_dir: Path) -> dict[str, Any]:
    """Load offline dump directory containing optional fdt, dmesg, sensors, sysfs, vendor."""
    bundle: dict[str, Any] = {
        "fdt_path": None,
        "dmesg": "",
        "sensors_text": "",
        "modules_symbols": "",
        "sysfs_kv": {},
        "vendor_files": [],
        "vendor_root": None,
    }
    if not dump_dir.is_dir():
        raise FileNotFoundError(f"sysfs dump directory does not exist: {dump_dir}")

    for candidate in ("fdt", "fdt.dtb", "live-fdt.dtb", "muyu-live-fdt.dtb", "live-fdt.dts", "fdt.dts"):
        p = dump_dir / candidate
        if p.is_file():
            bundle["fdt_path"] = p
            break

    for candidate in ("kmsg.txt", "dmesg.txt", "kernel.txt"):
        p = dump_dir / candidate
        if p.is_file():
            bundle["dmesg"] = p.read_text(encoding="utf-8", errors="replace")
            break

    for candidate in ("sensors.txt", "sensors_dumpsys.txt", "qsh_sensors.txt", "sensorservice.txt", "dumpsys_sensorservice.txt"):
        p = dump_dir / candidate
        if p.is_file():
            bundle["sensors_text"] = p.read_text(encoding="utf-8", errors="replace")
            break

    mod_sym = dump_dir / "modules_symbols.txt"
    if mod_sym.is_file():
        bundle["modules_symbols"] = mod_sym.read_text(encoding="utf-8", errors="replace")

    # Collect text sysfs key-value files under dump_dir and optional sysfs_bundle/ subdirectory
    search_roots = [dump_dir]
    nested_bundle = dump_dir / "sysfs_bundle"
    if nested_bundle.is_dir():
        search_roots.append(nested_bundle)

    for root in search_roots:
        for sub in ("gpu", "kgsl", "llcc", "backlight", "drm", "panel", "pmic_glink", "power_supply", "qcom-battery", "pen", "touch"):
            sub_dir = root / sub
            if not sub_dir.is_dir():
                continue
            for f in sorted(sub_dir.rglob("*")):
                if f.is_file():
                    rel = f.relative_to(root).as_posix()
                    try:
                        bundle["sysfs_kv"][rel] = f.read_text(encoding="utf-8", errors="replace").strip()
                    except OSError:
                        continue

        # Optional vendor/odm listing or directory
        vendor_dir = root / "vendor"
        if vendor_dir.is_dir():
            bundle["vendor_root"] = root
            bundle["vendor_files"].extend(
                sorted(f.relative_to(root).as_posix() for f in vendor_dir.rglob("*") if f.is_file())
            )
        odm_dir = root / "odm"
        if odm_dir.is_dir():
            bundle["vendor_files"].extend(
                sorted(f.relative_to(root).as_posix() for f in odm_dir.rglob("*") if f.is_file())
            )
        vendor_listing = root / "vendor_files.txt"
        if vendor_listing.is_file():
            for line in vendor_listing.read_text(encoding="utf-8", errors="replace").splitlines():
                s = line.strip().lstrip("/")
                if s:
                    bundle["vendor_files"].append(s)

    return bundle


# ---------------------------------------------------------------------------
# ADB live capture plan & runner (read-only)
# ---------------------------------------------------------------------------

def _reading(value: str) -> int | str:
    if re.fullmatch(r"-?[0-9]{1,20}", value):
        return int(value, 10)
    if re.fullmatch(r"-?0[xX][0-9a-fA-F]{1,16}", value):
        return int(value, 16)
    return UNVERIFIED_SENTINEL


def _wrap_adb_cmd(prefix: list[str], mode: str, shell_cmd: str, *, use_su: bool) -> list[str]:
    """Build an adb exec-out or shell command, optionally wrapped with KernelSU/root `su -c`."""
    if use_su:
        return [*prefix, mode, "su -c " + shlex.quote(shell_cmd)]
    return [*prefix, mode, shell_cmd]


def build_adb_capture_plan(
    adb_bin: str = "adb",
    target: str | None = None,
    *,
    use_su: bool = False,
) -> list[dict[str, Any]]:
    """Return read-only adb commands to harvest all 9 SM8635 hardware truths."""
    prefix = [adb_bin]
    if target:
        prefix.extend(["-s", target])
    return [
        {
            "name": "fdt",
            "cmd": _wrap_adb_cmd(prefix, "exec-out", "cat /sys/firmware/fdt", use_su=use_su),
            "binary": True,
        },
        {
            "name": "dmesg",
            "cmd": _wrap_adb_cmd(prefix, "shell", "dmesg", use_su=use_su),
            "binary": False,
        },
        {
            "name": "sensors",
            "cmd": _wrap_adb_cmd(prefix, "shell", "dumpsys sensorservice", use_su=use_su),
            "binary": False,
        },
        {
            "name": "gpu_sysfs",
            "cmd": _wrap_adb_cmd(
                prefix,
                "shell",
                "for f in gpu_model gpu_chip_id chip_id shader_processors num_sp rtu_fuse prr_support num_rings "
                "preemption gpu_llc_slice_enable gpuhtw_llc_slice_enable num_pwrlevels; do "
                "p=/sys/class/kgsl/kgsl-3d0/$f; [ -r \"$p\" ] && printf '%s=%s\\n' \"$f\" \"$(cat $p)\"; done; true",
                use_su=use_su,
            ),
            "binary": False,
        },
        {
            "name": "backlight_sysfs",
            "cmd": _wrap_adb_cmd(
                prefix,
                "shell",
                "for d in /sys/class/backlight/*; do [ -d \"$d\" ] || continue; "
                "for f in max_brightness brightness actual_brightness min_brightness; do "
                "[ -r \"$d/$f\" ] && printf '%s/%s=%s\\n' \"$(basename $d)\" \"$f\" \"$(cat $d/$f)\"; done; done; true",
                use_su=use_su,
            ),
            "binary": False,
        },
        {
            "name": "pen_pmic_sysfs",
            "cmd": _wrap_adb_cmd(
                prefix,
                "shell",
                "for f in pen_hall3 pen_hall4 pen_place_err pen_soc reverse_chg_state reverse_chg_mode "
                "reverse_pen_chg_state; do "
                "p=/sys/class/qcom-battery/$f; [ -r \"$p\" ] && printf 'qcom-battery/%s=%s\\n' \"$f\" \"$(cat $p)\"; done; "
                "for d in /sys/class/power_supply/* /sys/bus/platform/devices/*pmic_glink*; do "
                "for f in pen_hall3 pen_hall4 pen_place_err pen_soc reverse_pen_chg_state; do p=$d/$f; "
                "[ -r \"$p\" ] && printf '%s=%s\\n' \"$p\" \"$(cat $p)\"; done; done; true",
                use_su=use_su,
            ),
            "binary": False,
        },
        {
            "name": "vendor_files",
            "cmd": _wrap_adb_cmd(
                prefix,
                "shell",
                "ls -la /vendor/dsp/cdsp/fastrpc_shell_unsigned_3 /odm/lib64/camera/com.qti.sensormodule.* "
                "/vendor/lib64/camera/com.qti.sensormodule.* 2>/dev/null || true",
                use_su=use_su,
            ),
            "binary": False,
        },
    ]


def capture_from_adb(
    adb_bin: str = "adb",
    target: str | None = None,
    timeout_s: int = 20,
    *,
    use_su: bool = False,
) -> dict[str, Any]:
    """Execute read-only adb capture plan and return a normalized input bundle."""
    plan = build_adb_capture_plan(adb_bin=adb_bin, target=target, use_su=use_su)
    bundle: dict[str, Any] = {
        "fdt_blob": None,
        "dmesg": "",
        "sensors_text": "",
        "sysfs_kv": {},
        "vendor_files": [],
        "vendor_root": None,
        "capture_errors": [],
    }
    for step in plan:
        try:
            proc = subprocess.run(
                step["cmd"],
                capture_output=True,
                timeout=timeout_s,
                check=False,
            )
        except (OSError, subprocess.SubprocessError) as exc:
            bundle["capture_errors"].append(f"{step['name']}: {type(exc).__name__}")
            continue
        if proc.returncode != 0:
            bundle["capture_errors"].append(f"{step['name']}: exit={proc.returncode}")
            continue
        if step["binary"]:
            if not proc.stdout:
                bundle["capture_errors"].append("fdt: empty")
            else:
                bundle["fdt_blob"] = proc.stdout
        else:
            text = proc.stdout.decode("utf-8", errors="replace")
            if step["name"] == "dmesg":
                bundle["dmesg"] = text
            elif step["name"] == "sensors":
                bundle["sensors_text"] = text
            elif step["name"] in ("gpu_sysfs", "backlight_sysfs", "pen_pmic_sysfs"):
                prefix = step["name"].split("_")[0]
                for line in text.splitlines():
                    if "=" in line:
                        k, v = line.split("=", 1)
                        bundle["sysfs_kv"][f"{prefix}/{k.strip()}"] = v.strip()
            elif step["name"] == "vendor_files":
                for line in text.splitlines():
                    toks = line.strip().split()
                    if toks and ("/" in toks[-1]):
                        bundle["vendor_files"].append(toks[-1].lstrip("/"))
    return bundle


# ---------------------------------------------------------------------------
# Individual 9 hardware truth extractors
# ---------------------------------------------------------------------------

def _extract_item1_video_codec(
    nodes: dict[str, dict[str, bytes]],
    dmesg: str,
) -> dict[str, Any]:
    """1) video-codec@aa00000 / qcom,vidc@aa00000 dma-coherent property & VPU30 caps."""
    missing: list[str] = []
    video_matches = _find_nodes(
        nodes,
        name_substrings=("video-codec@aa00000", "video-codec@0aa00000", "qcom,vidc@aa00000", "qcom,vidc@0aa00000"),
        compat_substrings=("qcom,cliffs-vidc", "qcom,cliffs-iris", "qcom,sm8750-iris", "qcom,iris"),
        exclude_reserved=True,
    )
    smmu_matches = _find_nodes(
        nodes,
        name_substrings=("iommu@15000000", "apps-smmu@15000000", "apps_smmu"),
        compat_substrings=("qcom,sm8635-smmu-500", "qcom,sm8750-smmu-500", "qcom,smmu-500", "qcom,qsmmu-v500"),
        exclude_reserved=True,
    )
    # Prefer the apps-smmu@15000000 / iommu@15000000 node if multiple qsmmu-v500 nodes exist (e.g., kgsl-smmu@3da0000)
    apps_smmu_node = None
    for path, props in smmu_matches:
        if "15000000" in path.lower() or "apps" in path.lower():
            apps_smmu_node = (path, props)
            break
    if apps_smmu_node is None and smmu_matches:
        apps_smmu_node = smmu_matches[0]
    apps_smmu_coherent: bool | None = ("dma-coherent" in apps_smmu_node[1]) if apps_smmu_node else None

    node_path: str | None = None
    dma_coherent: bool | str = UNVERIFIED_SENTINEL
    compatibles: list[str] = []
    regs: list[dict[str, str]] = []
    iommu_sids: list[str] = []
    non_secure_cbs: list[dict[str, Any]] = []
    firmware_name: str | None = None
    vpu30_caps: dict[str, Any] = {}

    if video_matches:
        node_path, props = video_matches[0]
        direct_coherent = "dma-coherent" in props
        compatibles = prop_strings(props.get("compatible"))
        ac, sc = _parent_cells(nodes, node_path)
        for base, size in prop_u64_pairs(props.get("reg"), ac, sc):
            regs.append({"base": _hex(base), "size": _hex(size)})
        iommu_cells = prop_u32_list(props.get("iommus"))
        # Standard ARM SMMU #iommu-cells = <2>: <phandle sid mask> -> stride 3
        for idx in range(0, len(iommu_cells) - (len(iommu_cells) % 3), 3):
            iommu_sids.append(_hex(iommu_cells[idx + 1]))

        # Downstream Qualcomm qcom,vidc@aa00000 places dma-coherent & iommus on child non_secure*_cb nodes
        child_prefix = node_path + "/"
        for cpath, cprops in sorted(nodes.items()):
            if not cpath.startswith(child_prefix):
                continue
            cname = cpath.rsplit("/", 1)[-1].lower()
            ccompats = [c.lower() for c in prop_strings(cprops.get("compatible"))]
            is_ns_cb = (
                "non_secure" in cname
                or any("cb-ns" in c for c in ccompats)
            ) and "secure_non_pixel" not in cname and "cb-sec" not in " ".join(ccompats)
            if not is_ns_cb:
                continue
            cb_sids: list[str] = []
            cb_cells = prop_u32_list(cprops.get("iommus"))
            for idx in range(0, len(cb_cells) - (len(cb_cells) % 3), 3):
                sid_hex = _hex(cb_cells[idx + 1])
                cb_sids.append(sid_hex)
                if sid_hex not in iommu_sids:
                    iommu_sids.append(sid_hex)
            non_secure_cbs.append({
                "node": cpath,
                "dma_coherent": "dma-coherent" in cprops,
                "iommu_sids": cb_sids,
            })

        if direct_coherent:
            dma_coherent = True
        elif non_secure_cbs:
            dma_coherent = all(cb["dma_coherent"] for cb in non_secure_cbs)
        else:
            dma_coherent = False

        fw = prop_strings(props.get("firmware-name"))
        if fw:
            firmware_name = fw[0]
        for cap_key in ("qcom,vpu-ver", "vpu-version", "qcom,hw-ver", "qcom,max-mbpf", "qcom,vpp-pipes"):
            if cap_key in props:
                vals = prop_u32_list(props[cap_key])
                strs = prop_strings(props[cap_key])
                vpu30_caps[cap_key] = vals[0] if vals else (strs[0] if strs else True)
    else:
        missing.append(f"video-codec@aa00000 DT node ({UNVERIFIED_SENTINEL})")

    # Supplement VPU30 caps from dmesg
    if dmesg:
        m_ver = re.search(r"(?i)(?:iris|msm_video|vpu)[^\n]*(?:hw[_ ]?ver(?:sion)?|vpu[_ ]?ver)\s*[:=]\s*(0x[0-9a-f]+|\d+(?:\.\d+)*)", dmesg)
        if m_ver:
            vpu30_caps["dmesg_hw_version"] = m_ver.group(1)
        m_pipe = re.search(r"(?i)(?:PROD_IRIS3_2P|vpp[_ ]?pipes?\s*[:=]\s*(\d+))", dmesg)
        if m_pipe:
            vpu30_caps["vpp_pipes"] = int(m_pipe.group(1)) if m_pipe.group(1) else 2
        m_fw = re.search(r"(vpu\d+_\w+\.mbn)", dmesg)
        if m_fw and not firmware_name:
            firmware_name = m_fw.group(1)
        if re.search(r"(?i)vpu30", dmesg):
            vpu30_caps.setdefault("vpu_family", "VPU30")

    if not vpu30_caps:
        missing.append(f"VPU30 capabilities ({UNVERIFIED_SENTINEL})")

    if isinstance(dma_coherent, bool):
        boot_arg_rec = f"piano-video-coherent={1 if dma_coherent else 0}"
    else:
        boot_arg_rec = f"piano-video-coherent=0 (fallback; {UNVERIFIED_SENTINEL})"

    status = "verified" if (isinstance(dma_coherent, bool) and vpu30_caps) else (
        "partial" if (isinstance(dma_coherent, bool) or vpu30_caps) else "unverified"
    )
    return {
        "id": 1,
        "key": "video_codec",
        "title": "video-codec@aa00000 dma-coherent & VPU30 caps",
        "status": status,
        "node_path": node_path or UNVERIFIED_SENTINEL,
        "dma_coherent": dma_coherent,
        "apps_smmu_dma_coherent": apps_smmu_coherent if apps_smmu_coherent is not None else UNVERIFIED_SENTINEL,
        "non_secure_cbs": non_secure_cbs,
        "compatible": compatibles,
        "reg": regs,
        "iommu_sids": iommu_sids,
        "firmware_name": firmware_name or UNVERIFIED_SENTINEL,
        "vpu30_caps": vpu30_caps if vpu30_caps else UNVERIFIED_SENTINEL,
        "recommended_boot_arg": boot_arg_rec,
        "missing_fields": missing,
    }


def _parse_cliffs_llcc_table(modules_symbols: str) -> dict[str, int]:
    """Decode `Raw table dump for cliffs_data` (stride=52 B, 13 uint32 words/entry) into slice SCIDs."""
    if not modules_symbols:
        return {}
    m = re.search(r"Raw table dump for cliffs_data\b.*?\n((?:\s+[^\n]+\n)+)", modules_symbols)
    if not m:
        return {}
    words: list[int] = []
    for line in m.group(1).splitlines():
        m_row = re.match(r"^\s*\+[0-9a-fA-F]+:\s+([0-9a-fA-F\s]+)$", line)
        if not m_row:
            continue
        for tok in m_row.group(1).split():
            if len(tok) == 8:
                words.append(int(tok, 16))
    scids: dict[str, int] = {}
    stride_words = 13  # 52 bytes / 4
    for idx in range(0, len(words) - (len(words) % stride_words), stride_words):
        usecase_id = words[idx]
        slice_id = words[idx + 1]
        name = CLIFFS_LLCC_USECASE_TO_NAME.get(usecase_id)
        if name:
            scids[name] = slice_id
    return scids


def _extract_item2_gpu_llcc(
    nodes: dict[str, dict[str, bytes]],
    sysfs_kv: dict[str, str],
    dmesg: str,
    modules_symbols: str = "",
) -> dict[str, Any]:
    """2) Adreno A735 shader_processors / chip-id / RTU fuse / SMMU PRR / 4-ring / LLCC SCIDs."""
    missing: list[str] = []
    gpu_matches = _find_nodes(
        nodes,
        name_substrings=("kgsl-3d0", "gpu@3d00000", "adreno"),
        compat_substrings=("qcom,kgsl-3d0", "qcom,adreno"),
        exclude_reserved=True,
    )
    llcc_matches = _find_nodes(
        nodes,
        name_substrings=("cache-controller@25000000", "llcc"),
        compat_substrings=("qcom,llcc-v50", "qcom,cliffs-llcc"),
        exclude_reserved=True,
    )

    gpu_info: dict[str, Any] = {
        "node_path": UNVERIFIED_SENTINEL,
        "gpu_model": UNVERIFIED_SENTINEL,
        "chip_id": UNVERIFIED_SENTINEL,
        "ubwc_mode": UNVERIFIED_SENTINEL,
        "shader_processors": UNVERIFIED_SENTINEL,
        "rtu_fuse": UNVERIFIED_SENTINEL,
        "smmu_prr": UNVERIFIED_SENTINEL,
        "ring_count": UNVERIFIED_SENTINEL,
        "preemption": UNVERIFIED_SENTINEL,
        "gpu_llc_slice_enable": UNVERIFIED_SENTINEL,
        "gpuhtw_llc_slice_enable": UNVERIFIED_SENTINEL,
    }

    if gpu_matches:
        gpath, gprops = gpu_matches[0]
        gpu_info["node_path"] = gpath
        gmodel = prop_strings(gprops.get("qcom,gpu-model"))
        if gmodel:
            gpu_info["gpu_model"] = gmodel[0]
        for key, target in (
            ("qcom,chipid", "chip_id"),
            ("qcom,gpu-chipid", "chip_id"),
            ("qcom,ubwc-mode", "ubwc_mode"),
            ("qcom,shader-processors", "shader_processors"),
            ("qcom,num-sp", "shader_processors"),
            ("qcom,rtu-fuse", "rtu_fuse"),
            ("qcom,num-rings", "ring_count"),
            ("qcom,ringbuffer-count", "ring_count"),
        ):
            if key in gprops:
                vals = prop_u32_list(gprops[key])
                if vals:
                    gpu_info[target] = _hex(vals[0]) if target in ("chip_id", "rtu_fuse") else vals[0]
        if "qcom,smmu-prr" in gprops or "qcom,prr-bit" in gprops or "prr-support" in gprops:
            prr_vals = prop_u32_list(gprops.get("qcom,prr-bit") or gprops.get("qcom,smmu-prr"))
            gpu_info["smmu_prr"] = prr_vals[0] if prr_vals else True

    # Overlay sysfs gpu readings
    for k, v in sysfs_kv.items():
        kl = k.lower()
        base_k = kl.rsplit("/", 1)[-1]
        if not v:
            continue
        if base_k == "gpu_model" and gpu_info["gpu_model"] == UNVERIFIED_SENTINEL:
            gpu_info["gpu_model"] = v
        elif base_k in ("chip_id", "gpu_chip_id") and gpu_info["chip_id"] == UNVERIFIED_SENTINEL:
            gpu_info["chip_id"] = v
        elif base_k in ("shader_processors", "num_sp") and gpu_info["shader_processors"] == UNVERIFIED_SENTINEL:
            gpu_info["shader_processors"] = _reading(v)
        elif base_k in ("rtu_fuse", "raytracing") and gpu_info["rtu_fuse"] == UNVERIFIED_SENTINEL:
            gpu_info["rtu_fuse"] = v
        elif base_k in ("prr_support", "smmu_prr") and gpu_info["smmu_prr"] == UNVERIFIED_SENTINEL:
            gpu_info["smmu_prr"] = v.lower() in ("1", "true", "yes", "enabled") if v.lower() in ("0", "1", "true", "false", "yes", "no", "enabled", "disabled") else v
        elif base_k in ("num_rings", "ringbuffer_count") and gpu_info["ring_count"] == UNVERIFIED_SENTINEL:
            gpu_info["ring_count"] = _reading(v)
        elif base_k in ("preemption", "gpu_llc_slice_enable", "gpuhtw_llc_slice_enable"):
            gpu_info[base_k] = _reading(v)

    # Overlay dmesg readings
    if dmesg:
        if gpu_info["chip_id"] == UNVERIFIED_SENTINEL:
            m = re.search(r"(?i)(?:kgsl|adreno)[^\n]*chip[_-]?id\s*[:=]\s*(0x[0-9a-f]+)", dmesg)
            if m:
                gpu_info["chip_id"] = m.group(1).lower()
        if gpu_info["shader_processors"] == UNVERIFIED_SENTINEL:
            m = re.search(r"(?i)shader[_ ]processors?\s*[:=]\s*(\d+)", dmesg)
            if m:
                gpu_info["shader_processors"] = int(m.group(1))
        if gpu_info["rtu_fuse"] == UNVERIFIED_SENTINEL:
            m = re.search(r"(?i)rtu[_ ]?fuse\s*[:=]\s*(0x[0-9a-f]+|\d+|enabled|disabled)", dmesg)
            if m:
                gpu_info["rtu_fuse"] = m.group(1)
        if gpu_info["smmu_prr"] == UNVERIFIED_SENTINEL:
            m = re.search(r"(?i)(?:smmu[_ ]?prr|prr[_ ]?support)\s*[:=]\s*(\d+|true|false|enabled|disabled)", dmesg)
            if m:
                gpu_info["smmu_prr"] = m.group(1).lower() in ("1", "true", "enabled")
        if gpu_info["ring_count"] == UNVERIFIED_SENTINEL:
            m = re.search(r"(?i)(?:kgsl|adreno)[^\n]*(?:num[_ ]?rings?|ringbuffers?)\s*[:=]\s*(\d+)", dmesg)
            if m:
                gpu_info["ring_count"] = int(m.group(1))

    llcc_info: dict[str, Any] = {
        "node_path": UNVERIFIED_SENTINEL,
        "compatible": [],
        "reg": [],
        "cap_based_alloc_and_pwr_collapse": UNVERIFIED_SENTINEL,
        "scids": {name: UNVERIFIED_SENTINEL for name in TARGET_LLCC_SLICES},
    }
    if llcc_matches:
        lpath, lprops = llcc_matches[0]
        llcc_info["node_path"] = lpath
        llcc_info["compatible"] = prop_strings(lprops.get("compatible"))
        llcc_info["cap_based_alloc_and_pwr_collapse"] = "cap-based-alloc-and-pwr-collapse" in lprops
        ac, sc = _parent_cells(nodes, lpath)
        for base, size in prop_u64_pairs(lprops.get("reg"), ac, sc):
            llcc_info["reg"].append({"base": _hex(base), "size": _hex(size)})

    # Parse LLCC SCID entries from dmesg, sysfs llcc dump, or stock llcc-qcom.ko cliffs_data table
    llcc_text = dmesg + "\n" + "\n".join(v for k, v in sysfs_kv.items() if "llcc" in k.lower())
    for slice_name in TARGET_LLCC_SLICES:
        m = re.search(
            rf"(?i)\b{slice_name}\b[^\n]{{0,48}}?(?:scid|slice_id)\s*[:=]\s*(0x[0-9a-f]+|\d+)",
            llcc_text,
        )
        if not m:
            m = re.search(
                rf"(?i)(?:scid|slice_id)\s*[:=]\s*(0x[0-9a-f]+|\d+)[^\n]{{0,32}}?\b{slice_name}\b",
                llcc_text,
            )
        if m:
            llcc_info["scids"][slice_name] = _reading(m.group(1))

    cliffs_scids = _parse_cliffs_llcc_table(modules_symbols)
    if cliffs_scids:
        for slice_name in TARGET_LLCC_SLICES:
            if llcc_info["scids"][slice_name] == UNVERIFIED_SENTINEL and slice_name in cliffs_scids:
                llcc_info["scids"][slice_name] = cliffs_scids[slice_name]
        if "ISLAND1" in cliffs_scids:
            llcc_info["island1_scid"] = cliffs_scids["ISLAND1"]

    for fld in ("chip_id", "shader_processors", "rtu_fuse", "smmu_prr", "ring_count"):
        if gpu_info[fld] == UNVERIFIED_SENTINEL:
            missing.append(f"gpu.{fld} ({UNVERIFIED_SENTINEL})")
    for slice_name, val in llcc_info["scids"].items():
        if val == UNVERIFIED_SENTINEL:
            missing.append(f"llcc.scid.{slice_name} ({UNVERIFIED_SENTINEL})")

    total_checks = 5 + len(TARGET_LLCC_SLICES)
    found_checks = total_checks - len(missing)
    status = "verified" if found_checks == total_checks else ("partial" if found_checks > 0 else "unverified")
    return {
        "id": 2,
        "key": "gpu_llcc",
        "title": "Adreno A735 caps & LLCC (qcom,llcc-v50) SCIDs",
        "status": status,
        "gpu": gpu_info,
        "llcc": llcc_info,
        "missing_fields": missing,
    }


def _extract_item3_panic_dram_hole(
    nodes: dict[str, dict[str, bytes]],
    memreserve: list[tuple[int, int]],
) -> dict[str, Any]:
    """3) Candidate 126 KiB DRAM slot for piano-panic-record=."""
    missing: list[str] = []
    ddr_banks: list[tuple[int, int]] = []
    reserved_entries: list[dict[str, Any]] = []
    reserved_intervals: list[tuple[int, int]] = []
    ramoops_region: dict[str, str] | None = None
    ramoops_span: tuple[int, int] | None = None

    for path, props in nodes.items():
        dtype = prop_strings(props.get("device_type"))
        base_name = path.rsplit("/", 1)[-1].lower()
        if "memory" in dtype or base_name.startswith("memory@"):
            ac, sc = _parent_cells(nodes, path)
            for addr, size in prop_u64_pairs(props.get("reg"), ac, sc):
                if size > 0:
                    ddr_banks.append((addr, addr + size))
        if path.startswith("/reserved-memory/"):
            ac, sc = _parent_cells(nodes, path)
            compats = prop_strings(props.get("compatible"))
            for addr, size in prop_u64_pairs(props.get("reg"), ac, sc):
                if size == 0:
                    continue
                entry = {
                    "node": path,
                    "base": _hex(addr),
                    "end": _hex(addr + size),
                    "size": _hex(size),
                    "no_map": "no-map" in props,
                }
                reserved_entries.append(entry)
                reserved_intervals.append((addr, addr + size))
                if "ramoops" in base_name or "ramoops" in compats:
                    ramoops_region = {"node": path, "base": _hex(addr), "size": _hex(size)}
                    ramoops_span = (addr, addr + size)

    for addr, size in memreserve:
        if size > 0:
            reserved_intervals.append((addr, addr + size))
            reserved_entries.append({
                "node": "/memreserve/",
                "base": _hex(addr),
                "end": _hex(addr + size),
                "size": _hex(size),
                "no_map": True,
            })

    if not ddr_banks:
        missing.append(f"/memory DDR banks ({UNVERIFIED_SENTINEL})")
    if not reserved_entries:
        missing.append(f"/reserved-memory intervals ({UNVERIFIED_SENTINEL})")

    candidates: list[dict[str, Any]] = []
    recommended: dict[str, Any] | str = UNVERIFIED_SENTINEL
    overlap_check_passed: bool | str = UNVERIFIED_SENTINEL

    if ddr_banks and reserved_entries:
        # 1) Preferred safe slot: upper 128 KiB tail of reserved ramoops@a7000000 (0xa70e0000..0xa70ff800)
        # paired with pstore-console=0xa7000000 pstore-console-size=0xe0000.
        # Already no-map / FD_Reserved / UNCACHED_UNBUFFERED_XN in both Android & muyu UEFI/DTS,
        # strictly below uefi-fd@a7100000 and excluded from XNU OutsideEligible / PianoExtraRam.
        ramoops_tail_rec: dict[str, Any] | None = None
        if ramoops_span is not None:
            rbase, rend = ramoops_span
            tail_base = rbase + RAMOOPS_PANIC_TAIL_OFFSET
            tail_end = tail_base + PANIC_RECORD_SIZE
            capped_pstore = (rbase, rbase + RAMOOPS_PSTORE_CAP_SIZE)
            other_reserved = list(reserved_intervals)
            other_reserved.remove(ramoops_span)
            if (
                rbase == RAMOOPS_DEFAULT_BASE
                and any(lo <= tail_base and tail_end <= hi for lo, hi in ddr_banks)
                and rend >= rbase + RAMOOPS_DEFAULT_SIZE
                and tail_end <= rbase + RAMOOPS_DEFAULT_SIZE
                and not intervals_overlap((tail_base, tail_end), capped_pstore)
                and not any(intervals_overlap((tail_base, tail_end), iv) for iv in other_reserved)
            ):
                ramoops_tail_rec = {
                    "base": _hex(tail_base),
                    "size": _hex(PANIC_RECORD_SIZE),
                    "end": _hex(tail_end),
                    "boot_arg": f"piano-panic-record={_hex(tail_base)}",
                    "pstore_console_cap_arg": f"pstore-console-size={_hex(RAMOOPS_PSTORE_CAP_SIZE)}",
                    "pstore_console_range": f"{_hex(rbase)}..{_hex(rbase + RAMOOPS_PSTORE_CAP_SIZE)}",
                    "slot_type": "ramoops_tail_reserved",
                    "gap_size_kib": (RAMOOPS_DEFAULT_SIZE - RAMOOPS_PANIC_TAIL_OFFSET) // 1024,
                    "below_4g": tail_end <= 0x100000000,
                }

        # 2) Also enumerate unreserved low-DDR gaps for reference (WARNING: unreserved System RAM
        # such as 0xa7400000 is reclaimable by UEFI/XNU OutsideEligible unless explicitly added to
        # muyu.dts + MuyuBoardReserved.h + MemoryMapLib.c).
        guard_intervals = list(reserved_intervals)
        guard_intervals.append((RAMOOPS_DEFAULT_BASE, RAMOOPS_DEFAULT_BASE + RAMOOPS_DEFAULT_SIZE))
        free_gaps = subtract_intervals(ddr_banks, guard_intervals)

        ddr_candidates: list[dict[str, Any]] = []
        for fa, fb in free_gaps:
            # Prefer warm-reset-preserving low DDR (< 4 GiB, outside XNU high main window)
            if fa >= XNU_MAIN_WINDOW_START:
                continue
            aligned = (fa + PANIC_RECORD_ALIGN - 1) & ~(PANIC_RECORD_ALIGN - 1)
            if aligned + PANIC_RECORD_SIZE <= fb:
                cand_interval = (aligned, aligned + PANIC_RECORD_SIZE)
                overlaps_any = any(intervals_overlap(cand_interval, r) for r in guard_intervals)
                if not overlaps_any:
                    ddr_candidates.append({
                        "base": _hex(aligned),
                        "size": _hex(PANIC_RECORD_SIZE),
                        "end": _hex(aligned + PANIC_RECORD_SIZE),
                        "slot_type": "unreserved_ddr_gap",
                        "requires_dts_uefi_reservation": True,
                        "gap_size_kib": (fb - fa) // 1024,
                        "below_4g": aligned + PANIC_RECORD_SIZE <= 0x100000000,
                    })

        # Rank unreserved DDR gaps: below 4 GiB first, then nearest to ramoops@a7000000
        ddr_candidates.sort(key=lambda c: (not c["below_4g"], abs(int(c["base"], 16) - RAMOOPS_DEFAULT_BASE)))

        if ramoops_tail_rec is not None:
            candidates = [ramoops_tail_rec, *ddr_candidates]
            recommended = ramoops_tail_rec
            overlap_check_passed = True
        elif ddr_candidates:
            candidates = ddr_candidates
            missing.append("No reserved slot confirmed. Unreserved DDR gaps are informational only.")
        else:
            missing.append(f"non-overlapping 126 KiB low-DDR hole ({UNVERIFIED_SENTINEL})")

    status = "verified" if (isinstance(recommended, dict) and overlap_check_passed is True) else (
        "partial" if (ddr_banks or reserved_entries) else "unverified"
    )
    return {
        "id": 3,
        "key": "panic_dram_hole",
        "title": "126 KiB panic-record layout candidate (retention not tested)",
        "status": status,
        "required_bytes": PANIC_RECORD_SIZE,
        "ddr_bank_count": len(ddr_banks),
        "reserved_region_count": len(reserved_entries),
        "ramoops": ramoops_region or UNVERIFIED_SENTINEL,
        "overlap_check_passed": overlap_check_passed,
        "recommended": recommended,
        "candidates": candidates[:5],
        "missing_fields": missing,
    }


def _extract_item4_qsh_sensors_rgb(sensors_text: str, dmesg: str) -> dict[str, Any]:
    """4) QSH sensor list checking for 'rgb' / CCT channel (True Tone eligibility)."""
    missing: list[str] = []
    source_text = sensors_text.strip()
    # Display RGB log messages do not establish a sensor channel.

    sensors: list[str] = []
    als_matches: list[str] = []
    rgb_cct_matches: list[str] = []

    if source_text:
        for line in source_text.splitlines():
            s = line.strip()
            if not s:
                continue
            # Match typical dumpsys sensorservice or QSH list entries
            if "|" in s:
                name = s.split("|", 1)[0].strip()
                if name and len(name) <= 120:
                    sensors.append(name)
            elif re.match(r"^(?:0x[0-9a-fA-F]+|\d+)\)\s+", s):
                sensors.append(s)
            elif re.search(r"(?i)\b(als|ambient[_ ]light|rgb|crgb|cct|color[_ ]?temp|accel|gyro|mag|baro|hinge|hall)\b", s):
                sensors.append(s[:120])

            if re.search(r"(?i)\b(?:ambient[_ ]?light|als|light\s+sensor)\b", s):
                als_matches.append("ambient_light")
            if re.search(r"(?i)\b(?:rgb|crgb|cct|color[_ ]?temp(?:erature)?|als[_ ]?rgb|rgb[_ ]?als|spectrum)\b", s):
                rgb_cct_matches.append("rgb_or_cct")

    has_sensor_list = bool(sensors)
    if not has_sensor_list:
        missing.append(f"QSH sensor enumeration list ({UNVERIFIED_SENTINEL})")
        true_tone_eligible: bool | str = UNVERIFIED_SENTINEL
        rgb_present: bool | str = UNVERIFIED_SENTINEL
    else:
        rgb_present = bool(rgb_cct_matches)
        true_tone_eligible = bool(rgb_cct_matches)

    status = "verified" if has_sensor_list else "unverified"
    return {
        "id": 4,
        "key": "qsh_sensors_rgb",
        "title": "QSH sensor list RGB / CCT channel (True Tone eligibility)",
        "status": status,
        "sensor_entries_parsed": len(sensors),
        "als_channels": als_matches[:10],
        "rgb_cct_channels": rgb_cct_matches[:10],
        "rgb_cct_present": rgb_present,
        "true_tone_eligible": true_tone_eligible,
        "missing_fields": missing,
    }


def _extract_item5_panel_o81(
    nodes: dict[str, dict[str, bytes]],
    sysfs_kv: dict[str, str],
    dmesg: str,
) -> dict[str, Any]:
    """5) CSOT O81 panel INTF_AVR_CONTROL / VFP 30 Hz & minimum visible backlight floor."""
    missing: list[str] = []
    panel_matches = _find_nodes(
        nodes,
        name_substrings=("o81", "csot", "dsi_o81", "dsi-panel"),
        compat_substrings=("qcom,mdss-dsi-panel",),
    )
    bl_matches = _find_nodes(
        nodes,
        name_substrings=("ktz8866",),
        compat_substrings=("ktz8866",),
    )

    panel_name: str | None = None
    dfps_list: list[int] = []
    qsync_min_hz: int | None = None
    avr_info: dict[str, Any] = {}
    vfp_30hz: int | None = None
    bl_min_level: int | None = None
    bl_max_level: int | None = None

    for path, props in panel_matches:
        pname = prop_strings(props.get("qcom,mdss-dsi-panel-name"))
        if pname and not panel_name:
            panel_name = pname[0]
        for dfps_k in (
            "qcom,mdss-dsi-supported-dfps-list",
            "qcom,mdss-dsi-dfps-list",
            "qcom,dsi-supported-dfps-list",
        ):
            if dfps_k in props and not dfps_list:
                dfps_list = prop_u32_list(props[dfps_k])
        if "qcom,mdss-dsi-pan-fps-update" in props:
            fps_upd = prop_strings(props["qcom,mdss-dsi-pan-fps-update"])
            if fps_upd:
                avr_info["fps_update_mode"] = fps_upd[0]
        if "qcom,mdss-dsi-pan-enable-dynamic-fps" in props or "qcom,mdss-dsi-dyn-fps-enabled" in props:
            avr_info["dyn_fps_enabled"] = True
        if "qcom,mdss-dsi-qsync-min-refresh-rate" in props:
            vals = prop_u32_list(props["qcom,mdss-dsi-qsync-min-refresh-rate"])
            if vals:
                qsync_min_hz = vals[0]
        if "qcom,mdss-dsi-avr-step-rate" in props:
            avr_info["avr_step_rate"] = prop_u32_list(props["qcom,mdss-dsi-avr-step-rate"])
        if "qcom,mdss-dsi-panel-vfp" in props:
            vals = prop_u32_list(props["qcom,mdss-dsi-panel-vfp"])
            if vals:
                if "30" in path or "30hz" in path.lower():
                    vfp_30hz = vals[0]
                else:
                    avr_info.setdefault("panel_vfp_samples", []).append({path.rsplit("/", 1)[-1]: vals[0]})
        if "qcom,mdss-dsi-vfp-30hz" in props:
            vals = prop_u32_list(props["qcom,mdss-dsi-vfp-30hz"])
            if vals:
                vfp_30hz = vals[0]
        # Derive 30 Hz porch-mode VFP from child timing@* nodes when dfps_immediate_porch_mode_vfp is used
        if vfp_30hz is None:
            child_prefix = path + "/"
            for cpath, cprops in sorted(nodes.items()):
                if not cpath.startswith(child_prefix):
                    continue
                if "timing@" not in cpath.lower():
                    continue
                t_fps_list = prop_u32_list(cprops.get("mi,mdss-dsi-supported-fps-list"))
                t_rate = prop_u32_list(cprops.get("qcom,mdss-dsi-panel-framerate"))
                t_vfp = prop_u32_list(cprops.get("qcom,mdss-dsi-panel-vfp"))
                t_h = prop_u32_list(cprops.get("qcom,mdss-dsi-panel-height"))
                t_vbp = prop_u32_list(cprops.get("qcom,mdss-dsi-panel-vbp"))
                t_vs = prop_u32_list(cprops.get("qcom,mdss-dsi-panel-vsync-pulse-width"))
                if 30 in t_fps_list and t_rate and t_vfp and t_h and t_vbp and t_vs and t_rate[0] >= 30:
                    vactive_end = t_h[0] + t_vbp[0] + t_vs[0]
                    vtotal_base = vactive_end + t_vfp[0]
                    vfp_30hz = (vtotal_base * t_rate[0]) // 30 - vactive_end
                    avr_info["vfp_30hz_timing_node"] = cpath.rsplit("/", 1)[-1]
                    break
        for bl_k in ("qcom,mdss-dsi-bl-min-level", "mi,mdss-dsi-bl-min-level"):
            if bl_k in props and bl_min_level is None:
                vals = prop_u32_list(props[bl_k])
                if vals:
                    bl_min_level = vals[0]
        for bl_k in ("qcom,mdss-dsi-bl-max-level", "mi,mdss-dsi-bl-max-level"):
            if bl_k in props and bl_max_level is None:
                vals = prop_u32_list(props[bl_k])
                if vals:
                    bl_max_level = vals[0]

    for k, v in sysfs_kv.items():
        kl = k.lower()
        if not v:
            continue
        if kl.endswith("min_brightness") and bl_min_level is None and v.isdigit():
            bl_min_level = int(v)
        elif kl.endswith("max_brightness") and bl_max_level is None and v.isdigit():
            bl_max_level = int(v)
        elif "avr" in kl:
            avr_info["sysfs_" + kl.rsplit("/", 1)[-1]] = v

    if dmesg:
        m_avr = re.search(r"(?i)INTF_AVR_CONTROL\s*[:=]\s*(0x[0-9a-f]+|\d+)", dmesg)
        if m_avr:
            avr_info["intf_avr_control"] = m_avr.group(1)
        if vfp_30hz is None:
            m_vfp = re.search(r"(?i)vfp[_ ]?30\s*hz\s*[:=]\s*(\d+)", dmesg)
            if m_vfp:
                vfp_30hz = int(m_vfp.group(1))
        if bl_min_level is None:
            m_bl = re.search(r"(?i)(?:ktz8866|o81)[^\n]*min[_ ]?(?:bl|backlight|level)\s*[:=]\s*(\d+)", dmesg)
            if m_bl:
                bl_min_level = int(m_bl.group(1))

    if not panel_name:
        missing.append(f"CSOT O81 panel node ({UNVERIFIED_SENTINEL})")
    if not avr_info and vfp_30hz is None:
        missing.append(f"INTF_AVR_CONTROL / VFP 30 Hz ({UNVERIFIED_SENTINEL})")
    if bl_min_level is None:
        missing.append(f"minimum visible backlight floor ({UNVERIFIED_SENTINEL})")

    found = sum([bool(panel_name), bool(avr_info or vfp_30hz is not None), bl_min_level is not None])
    status = "verified" if found == 3 else ("partial" if found > 0 else "unverified")
    return {
        "id": 5,
        "key": "panel_o81_avr_backlight",
        "title": "CSOT O81 INTF_AVR_CONTROL / VFP 30 Hz & minimum backlight floor",
        "status": status,
        "panel_name": panel_name or UNVERIFIED_SENTINEL,
        "dfps_list_hz": dfps_list,
        "qsync_min_hz": qsync_min_hz if qsync_min_hz is not None else UNVERIFIED_SENTINEL,
        "vfp_30hz": vfp_30hz if vfp_30hz is not None else UNVERIFIED_SENTINEL,
        "avr_control": avr_info if avr_info else UNVERIFIED_SENTINEL,
        "backlight_min_floor": bl_min_level if bl_min_level is not None else UNVERIFIED_SENTINEL,
        "backlight_max_level": bl_max_level if bl_max_level is not None else UNVERIFIED_SENTINEL,
        "ktz8866_nodes": [p for p, _ in bl_matches],
        "missing_fields": missing,
    }


def _extract_item6_camera_dt(
    nodes: dict[str, dict[str, bytes]],
    dmesg: str,
    vendor_files: list[str],
) -> dict[str, Any]:
    """6) Camera DT nodes (S5KJN1SQ03, OV32D40, GT9764, CAMCC, CSIPHY1/4, VFE_LITE, SMMU SIDs)."""
    missing: list[str] = []
    camcc_nodes = _find_nodes(
        nodes,
        name_substrings=("ade0000", "cam_cc", "camcc"),
        compat_substrings=("qcom,cliffs-camcc", "qcom,sm8635-camcc", "camcc"),
    )
    csiphy_nodes = _find_nodes(
        nodes,
        name_substrings=("csiphy",),
        compat_substrings=("qcom,csiphy",),
    )
    vfe_lite_nodes = _find_nodes(
        nodes,
        name_substrings=("vfe-lite", "vfe_lite", "ife-lite", "ife_lite"),
        compat_substrings=("qcom,ife-lite", "qcom,vfe-lite"),
    )

    smmu_sids: set[str] = set()
    cam_sensor_nodes: list[dict[str, Any]] = []
    for path, props in nodes.items():
        pl = path.lower()
        compats = [c.lower() for c in prop_strings(props.get("compatible"))]
        is_cam = any(tok in pl for tok in ("cam", "csiphy", "vfe", "ife", "cci", "actuator")) or any(
            "cam" in c or "csiphy" in c or "ife" in c for c in compats
        )
        if not is_cam:
            continue
        iommu_cells = prop_u32_list(props.get("iommus"))
        for idx in range(0, len(iommu_cells) - (len(iommu_cells) % 3), 3):
            smmu_sids.add(_hex(iommu_cells[idx + 1]))
        if any(k in pl for k in ("cam-sensor", "sensor@", "actuator")) or any(
            k in c for c in compats for k in ("qcom,cam-sensor", "qcom,actuator")
        ):
            cell_idx = prop_u32_list(props.get("cell-index"))
            cci_master = prop_u32_list(props.get("cci-master"))
            cam_sensor_nodes.append({
                "node": path,
                "compatible": prop_strings(props.get("compatible")),
                "cell_index": cell_idx[0] if cell_idx else None,
                "cci_master": cci_master[0] if cci_master else None,
                "status": _node_status(props),
            })

    # Detect specific modules S5KJN1SQ03, OV32D40, GT9764 across DT, dmesg, vendor listing
    haystack = "\n".join([
        *nodes.keys(),
        *(s for props in nodes.values() for v in props.values() for s in prop_strings(v)),
        dmesg,
        *vendor_files,
    ]).lower()

    modules = {
        "S5KJN1SQ03": "s5kjn1" in haystack,
        "OV32D40": "ov32d40" in haystack,
        "GT9764": "gt9764" in haystack,
    }

    csiphy_summary: list[dict[str, Any]] = []
    csiphy_indices: set[int] = set()
    for path, props in csiphy_nodes:
        idx_list = prop_u32_list(props.get("cell-index"))
        idx = idx_list[0] if idx_list else None
        if idx is not None:
            csiphy_indices.add(idx)
        ac, sc = _parent_cells(nodes, path)
        regs = [{"base": _hex(b), "size": _hex(s)} for b, s in prop_u64_pairs(props.get("reg"), ac, sc)]
        csiphy_summary.append({
            "node": path,
            "cell_index": idx,
            "reg": regs,
            "status": _node_status(props),
        })

    if not camcc_nodes:
        missing.append(f"CAMCC DT node ({UNVERIFIED_SENTINEL})")
    if not ({1, 4} <= csiphy_indices):
        missing.append(f"CSIPHY1/4 DT nodes (seen indices={sorted(csiphy_indices)}; {UNVERIFIED_SENTINEL})")
    if not vfe_lite_nodes:
        missing.append(f"VFE_LITE DT node ({UNVERIFIED_SENTINEL})")
    if not smmu_sids:
        missing.append(f"Camera SMMU SIDs ({UNVERIFIED_SENTINEL})")
    for mod_name, present in modules.items():
        if not present:
            missing.append(f"Camera module {mod_name} ({UNVERIFIED_SENTINEL})")

    total = 7
    found = total - len(missing)
    status = "verified" if found == total else ("partial" if found > 0 else "unverified")
    return {
        "id": 6,
        "key": "camera_dt",
        "title": "Camera DT nodes (S5KJN1SQ03, OV32D40, GT9764, CAMCC, CSIPHY1/4, VFE_LITE, SMMU SIDs)",
        "status": status,
        "modules": modules,
        "camcc_nodes": [p for p, _ in camcc_nodes],
        "csiphy_nodes": csiphy_summary,
        "vfe_lite_nodes": [p for p, _ in vfe_lite_nodes],
        "smmu_sids": sorted(smmu_sids, key=lambda x: int(x, 16)),
        "sensor_actuator_dt_nodes": cam_sensor_nodes,
        "missing_fields": missing,
    }


def _extract_item7_usb3_dp_qmp_wcd(nodes: dict[str, dict[str, bytes]]) -> dict[str, Any]:
    """7) USB3 + 2-lane DP QMP Combo PHY & HBR3 / WCD9395 SBU switch DT nodes."""
    missing: list[str] = []
    qmp_nodes = _find_nodes(
        nodes,
        name_substrings=("ssphy@88e8000", "usb_qmp_dp_phy", "qmp-usb3-dp"),
        compat_substrings=("qcom,usb-qmp-dp-phy", "qcom,qmp-usb3-dp-phy", "qcom,sm8635-qmp-usb3-dp-phy"),
    )
    dp_nodes = _find_nodes(
        nodes,
        name_substrings=("sde_dp", "dp@af54000", "dp@ae154000", "displayport"),
        compat_substrings=("qcom,dp-display", "qcom,sde-dp"),
    )
    wcd_nodes = _find_nodes(
        nodes,
        name_substrings=("wcd939x", "wcd_usbss", "wcd9395"),
        compat_substrings=("qcom,wcd939x-i2c", "qcom,wcd9395"),
    )

    qmp_info: dict[str, Any] = {"node_path": UNVERIFIED_SENTINEL}
    if qmp_nodes:
        qpath, qprops = qmp_nodes[0]
        ac, sc = _parent_cells(nodes, qpath)
        ver = prop_u32_list(qprops.get("phy-version"))
        pll_rev = prop_strings(qprops.get("pll-revision"))
        qmp_info = {
            "node_path": qpath,
            "compatible": prop_strings(qprops.get("compatible")),
            "reg": [{"base": _hex(b), "size": _hex(s)} for b, s in prop_u64_pairs(qprops.get("reg"), ac, sc)],
            "phy_version": _hex(ver[0]) if ver else UNVERIFIED_SENTINEL,
            "pll_revision": pll_rev[0] if pll_rev else UNVERIFIED_SENTINEL,
            "aux_cfg_present": sum(1 for i in range(10) if f"aux-cfg{i}" in qprops),
            "status": _node_status(qprops),
        }
    else:
        missing.append(f"USB3/DP QMP Combo PHY DT node ({UNVERIFIED_SENTINEL})")

    dp_info: dict[str, Any] = {"node_path": UNVERIFIED_SENTINEL}
    if dp_nodes:
        dpath, dprops = dp_nodes[0]
        max_pclk = prop_u32_list(dprops.get("qcom,max-pclk-frequency-khz"))
        max_lclk = prop_u32_list(dprops.get("qcom,max-lclk-frequency-khz"))
        lanes = prop_u32_list(dprops.get("data-lanes") or dprops.get("qcom,max-dp-lanes"))
        lclk_val = max_lclk[0] if max_lclk else None
        hbr3_capable: bool | str = (lclk_val >= 810000) if lclk_val is not None else UNVERIFIED_SENTINEL
        # Downstream SM8635 sde_dp places qcom,phy-version / qcom,pll-revision / qcom,aux-cfg*-settings here
        if qmp_nodes:
            if qmp_info.get("phy_version") == UNVERIFIED_SENTINEL:
                d_ver = prop_u32_list(dprops.get("qcom,phy-version"))
                if d_ver:
                    qmp_info["phy_version"] = _hex(d_ver[0])
            if qmp_info.get("pll_revision") == UNVERIFIED_SENTINEL:
                d_rev = prop_strings(dprops.get("qcom,pll-revision"))
                if d_rev:
                    qmp_info["pll_revision"] = d_rev[0]
            if qmp_info.get("aux_cfg_present", 0) == 0:
                qmp_info["aux_cfg_present"] = sum(
                    1 for i in range(10)
                    if f"qcom,aux-cfg{i}-settings" in dprops or f"aux-cfg{i}" in dprops
                )
        dp_info = {
            "node_path": dpath,
            "compatible": prop_strings(dprops.get("compatible")),
            "max_pclk_khz": max_pclk[0] if max_pclk else UNVERIFIED_SENTINEL,
            "max_lclk_khz": lclk_val if lclk_val is not None else UNVERIFIED_SENTINEL,
            "hbr3_capable": hbr3_capable,
            "lane_count": len(lanes) if len(lanes) > 1 else (lanes[0] if lanes else UNVERIFIED_SENTINEL),
            "widebus": ("qcom,widebus-supported" in dprops or "qcom,widebus-enable" in dprops),
            "dsc": ("qcom,dsc-supported" in dprops or "qcom,dsc-feature-enable" in dprops),
            "fec": ("qcom,fec-supported" in dprops or "qcom,fec-feature-enable" in dprops),
            "status": _node_status(dprops),
        }
    else:
        missing.append(f"DisplayPort controller (sde_dp / HBR3) DT node ({UNVERIFIED_SENTINEL})")

    wcd_info: dict[str, Any] = {"node_path": UNVERIFIED_SENTINEL}
    if wcd_nodes:
        wpath, wprops = wcd_nodes[0]
        i2c_reg = prop_u32_list(wprops.get("reg"))
        wcd_info = {
            "node_path": wpath,
            "compatible": prop_strings(wprops.get("compatible")),
            "i2c_addr": _hex(i2c_reg[0]) if i2c_reg else UNVERIFIED_SENTINEL,
            "has_reset_gpio": any("reset" in k for k in wprops),
            "has_vdd_supply": any("vdd" in k for k in wprops),
            "status": _node_status(wprops),
        }
    else:
        missing.append(f"WCD9395 SBU switch DT node ({UNVERIFIED_SENTINEL})")

    found = 3 - len(missing)
    status = "verified" if found == 3 else ("partial" if found > 0 else "unverified")
    return {
        "id": 7,
        "key": "usb3_dp_qmp_wcd",
        "title": "USB3 + 2-lane DP QMP Combo PHY & HBR3 / WCD9395 SBU switch",
        "status": status,
        "qmp_combo_phy": qmp_info,
        "dp_controller": dp_info,
        "wcd9395_sbu_switch": wcd_info,
        "missing_fields": missing,
    }


def _extract_item8_focus_pen_pmic(
    nodes: dict[str, dict[str, bytes]],
    sysfs_kv: dict[str, str],
    dmesg: str,
) -> dict[str, Any]:
    """8) Xiaomi Focus Pen NT36532 / PMIC GLINK (PEN_HALL3/4, REVERSE_PEN_CHG_STATE, PEN_SOC)."""
    missing: list[str] = []
    nvt_nodes = _find_nodes(
        nodes,
        name_substrings=("novatek", "nt36532", "nvt-ts"),
        compat_substrings=("novatek,nvt-ts-spi", "novatek,nt36532"),
    )
    pmic_nodes = _find_nodes(
        nodes,
        name_substrings=("pmic_glink", "pmic-glink", "battery_charger"),
        compat_substrings=("qcom,pmic-glink", "qcom,battery_charger", "qcom,battery-charger"),
    )

    nt36532_info: dict[str, Any] = {
        "node_path": nvt_nodes[0][0] if nvt_nodes else UNVERIFIED_SENTINEL,
        "compatible": prop_strings(nvt_nodes[0][1].get("compatible")) if nvt_nodes else [],
        "nvt_pid": UNVERIFIED_SENTINEL,
        "extend_cmds_observed": [],
    }
    if dmesg:
        m_pid = re.search(r"(?i)nvt_pid\s*[:=]\s*(0x[0-9a-f]+)", dmesg)
        if m_pid:
            nt36532_info["nvt_pid"] = m_pid.group(1).lower()
        for m_cmd in re.finditer(r"nvt_set_extend_custom_cmd\(([^)]+)\)", dmesg):
            code = m_cmd.group(1).strip()
            if re.fullmatch(r"(?:0x[0-9a-fA-F]{1,4}|[0-9]{1,5})", code):
                nt36532_info["extend_cmds_observed"].append(code)

    pmic_props: dict[str, Any] = {name: UNVERIFIED_SENTINEL for name in TARGET_PEN_PROPS}
    # Pass 1: exact sysfs attribute basenames (prevents pen_hall3_s clobbering pen_hall3)
    for k, v in sysfs_kv.items():
        if v == "":
            continue
        base_u = k.rsplit("/", 1)[-1].upper()
        target_prop = PEN_SYSFS_EXACT_MAP.get(base_u)
        if target_prop is not None:
            pmic_props[target_prop] = _reading(v)
    # Pass 2: qcom-battery alias fallback (e.g. /sys/class/qcom-battery/reverse_chg_state -> REVERSE_PEN_CHG_STATE)
    for k, v in sysfs_kv.items():
        if v == "":
            continue
        base_u = k.rsplit("/", 1)[-1].upper()
        target_prop = PEN_SYSFS_FALLBACK_MAP.get(base_u)
        if target_prop is not None and pmic_props[target_prop] == UNVERIFIED_SENTINEL:
            pmic_props[target_prop] = _reading(v)

    if dmesg:
        for prop in TARGET_PEN_PROPS:
            if pmic_props[prop] != UNVERIFIED_SENTINEL:
                continue
            m = re.search(
                rf"(?:^|[^A-Za-z0-9_])(?:POWER_SUPPLY_|XM_PROP_)?{prop}\b\s*(?:[:=]|is\s+)\s*(-?(?:0x)?[0-9a-fA-F]+)",
                dmesg,
            )
            if m:
                pmic_props[prop] = _reading(m.group(1))

    if not nvt_nodes:
        missing.append(f"NT36532 touch/pen DT node ({UNVERIFIED_SENTINEL})")
    if not pmic_nodes:
        missing.append(f"PMIC GLINK DT node ({UNVERIFIED_SENTINEL})")
    for prop in ("PEN_HALL3", "PEN_HALL4", "REVERSE_PEN_CHG_STATE", "PEN_SOC"):
        if pmic_props[prop] == UNVERIFIED_SENTINEL:
            missing.append(f"pmic_glink.{prop} ({UNVERIFIED_SENTINEL})")

    total = 6
    found = total - len(missing)
    status = "verified" if found == total else ("partial" if found > 0 else "unverified")
    return {
        "id": 8,
        "key": "focus_pen_pmic",
        "title": "Xiaomi Focus Pen NT36532 / PMIC GLINK properties",
        "status": status,
        "nt36532": nt36532_info,
        "pmic_glink_nodes": [p for p, _ in pmic_nodes],
        "pmic_glink_properties": pmic_props,
        "missing_fields": missing,
    }


def _extract_item9_hexagon_cdsp(
    nodes: dict[str, dict[str, bytes]],
    dmesg: str,
    vendor_files: list[str],
    vendor_root: Path | None,
) -> dict[str, Any]:
    """9) Hexagon CDSP: cdsp_pas, cdsp_region, q6_cdsp_dtb_region, compute CBs, VTCM/HMX, shell."""
    missing: list[str] = []
    cdsp_pas_nodes = _find_nodes(
        nodes,
        name_substrings=("cdsp_pas", "remoteproc-cdsp", "cdsp@"),
        compat_substrings=("qcom,cliffs-cdsp-pas", "qcom,sm8635-cdsp-pas", "cdsp-pas"),
        exclude_reserved=True,
    )
    cdsp_region_nodes = _find_nodes(nodes, name_substrings=("cdsp_region", "cdsp-region"))
    cdsp_dtb_nodes = _find_nodes(nodes, name_substrings=("q6_cdsp_dtb_region", "cdsp_dtb_region", "cdsp-dtb"))
    cb_nodes = _find_nodes(
        nodes,
        name_substrings=("fastrpc_compute_cb", "compute_cb", "compute-cb"),
        compat_substrings=("qcom,msm-fastrpc-compute-cb", "qcom,fastrpc-compute-cb"),
        exclude_reserved=True,
    )
    vtcm_nodes = _find_nodes(nodes, name_substrings=("vtcm",), compat_substrings=("vtcm",))
    hmx_nodes = _find_nodes(nodes, name_substrings=("hmx",), compat_substrings=("hmx",), exclude_reserved=True)

    def _region_info(matches: list[tuple[str, dict[str, bytes]]]) -> dict[str, Any] | str:
        if not matches:
            return UNVERIFIED_SENTINEL
        path, props = matches[0]
        ac, sc = _parent_cells(nodes, path)
        pairs = prop_u64_pairs(props.get("reg"), ac, sc)
        if not pairs:
            return {"node": path, "reg": UNVERIFIED_SENTINEL}
        base, size = pairs[0]
        return {
            "node": path,
            "base": _hex(base),
            "size": _hex(size),
            "end": _hex(base + size),
            "no_map": "no-map" in props,
        }

    cdsp_pas_info: dict[str, Any] | str = UNVERIFIED_SENTINEL
    if cdsp_pas_nodes:
        ppath, pprops = cdsp_pas_nodes[0]
        fw = prop_strings(pprops.get("firmware-name"))
        cdsp_pas_info = {
            "node": ppath,
            "compatible": prop_strings(pprops.get("compatible")),
            "firmware_name": fw[0] if fw else UNVERIFIED_SENTINEL,
            "status": _node_status(pprops),
        }
    else:
        missing.append(f"cdsp_pas DT node ({UNVERIFIED_SENTINEL})")

    cdsp_region = _region_info(cdsp_region_nodes)
    if cdsp_region == UNVERIFIED_SENTINEL:
        missing.append(f"cdsp_region reserved-memory ({UNVERIFIED_SENTINEL})")

    cdsp_dtb = _region_info(cdsp_dtb_nodes)
    if cdsp_dtb == UNVERIFIED_SENTINEL:
        missing.append(f"q6_cdsp_dtb_region reserved-memory ({UNVERIFIED_SENTINEL})")

    compute_cbs: list[dict[str, Any]] = []
    for path, props in cb_nodes:
        iommu_cells = prop_u32_list(props.get("iommus"))
        sids = [_hex(iommu_cells[i + 1]) for i in range(0, len(iommu_cells) - (len(iommu_cells) % 3), 3)]
        nsess = prop_u32_list(props.get("qcom,nsessions"))
        labels = prop_strings(props.get("label"))
        compute_cbs.append({
            "node": path,
            "label": labels[0] if labels else path.rsplit("/", 1)[-1],
            "iommu_sids": sids,
            "nsessions": nsess[0] if nsess else None,
            "dma_coherent": "dma-coherent" in props,
        })
    if not compute_cbs:
        missing.append(f"CDSP SMMU compute CBs ({UNVERIFIED_SENTINEL})")

    vtcm_hmx: dict[str, Any] = {
        "vtcm_nodes": [p for p, _ in vtcm_nodes],
        "hmx_nodes": [p for p, _ in hmx_nodes],
        "vtcm_size_bytes": UNVERIFIED_SENTINEL,
        "hmx_present": bool(hmx_nodes),
    }
    for _, props in (*cdsp_pas_nodes, *vtcm_nodes):
        if "qcom,vtcm-size" in props:
            vals = prop_u32_list(props["qcom,vtcm-size"])
            if vals:
                vtcm_hmx["vtcm_size_bytes"] = vals[0]
    if dmesg:
        if vtcm_hmx["vtcm_size_bytes"] == UNVERIFIED_SENTINEL:
            m_vtcm = re.search(r"(?i)vtcm[^\n]*(?:size\s*[:=]\s*(0x[0-9a-f]+|\d+))", dmesg)
            if m_vtcm:
                vtcm_hmx["vtcm_size_bytes"] = _reading(m_vtcm.group(1))
        if not vtcm_hmx["hmx_present"] and re.search(r"(?i)\bhmx\b", dmesg):
            vtcm_hmx["hmx_present"] = True
    if not vtcm_hmx["vtcm_nodes"] and vtcm_hmx["vtcm_size_bytes"] == UNVERIFIED_SENTINEL and not vtcm_hmx["hmx_present"]:
        missing.append(f"CDSP VTCM/HMX info ({UNVERIFIED_SENTINEL})")

    shell_info: dict[str, Any] = {
        "device_path": CDSP_SHELL_DEVICE_PATH,
        "present": False,
        "size_bytes": UNVERIFIED_SENTINEL,
        "sha256": UNVERIFIED_SENTINEL,
    }
    norm_vendor = {f.lstrip("/") for f in vendor_files}
    if CDSP_SHELL_REL_PATH in norm_vendor:
        shell_info["present"] = True
        if vendor_root is not None:
            shell_file = vendor_root / CDSP_SHELL_REL_PATH
            if shell_file.is_file():
                raw = shell_file.read_bytes()
                shell_info["size_bytes"] = len(raw)
                shell_info["sha256"] = hashlib.sha256(raw).hexdigest()
    else:
        missing.append(f"{CDSP_SHELL_DEVICE_PATH} ({UNVERIFIED_SENTINEL})")

    total = 6
    found = total - len(missing)
    status = "verified" if found == total else ("partial" if found > 0 else "unverified")
    return {
        "id": 9,
        "key": "hexagon_cdsp",
        "title": "Hexagon CDSP (cdsp_pas, regions, compute CBs, VTCM/HMX, fastrpc_shell_unsigned_3)",
        "status": status,
        "cdsp_pas": cdsp_pas_info,
        "cdsp_region": cdsp_region,
        "q6_cdsp_dtb_region": cdsp_dtb,
        "smmu_compute_cbs": compute_cbs,
        "vtcm_hmx": vtcm_hmx,
        "fastrpc_shell_unsigned_3": shell_info,
        "missing_fields": missing,
    }


# ---------------------------------------------------------------------------
# Full report orchestration & Markdown renderer
# ---------------------------------------------------------------------------

def build_truth_report(
    *,
    nodes: dict[str, dict[str, bytes]],
    memreserve: list[tuple[int, int]],
    dmesg: str = "",
    sensors_text: str = "",
    sysfs_kv: dict[str, str] | None = None,
    vendor_files: list[str] | None = None,
    vendor_root: Path | None = None,
    modules_symbols: str = "",
    source_mode: str = "offline",
) -> dict[str, Any]:
    """Run all 9 SM8635 hardware truth extractors and return a structured report."""
    kv = sysfs_kv or {}
    vfiles = vendor_files or []
    items = [
        _extract_item1_video_codec(nodes, dmesg),
        _extract_item2_gpu_llcc(nodes, kv, dmesg, modules_symbols),
        _extract_item3_panic_dram_hole(nodes, memreserve),
        _extract_item4_qsh_sensors_rgb(sensors_text, dmesg),
        _extract_item5_panel_o81(nodes, kv, dmesg),
        _extract_item6_camera_dt(nodes, dmesg, vfiles),
        _extract_item7_usb3_dp_qmp_wcd(nodes),
        _extract_item8_focus_pen_pmic(nodes, kv, dmesg),
        _extract_item9_hexagon_cdsp(nodes, dmesg, vfiles, vendor_root),
    ]
    counts = {
        "verified": sum(1 for it in items if it["status"] == "verified"),
        "partial": sum(1 for it in items if it["status"] == "partial"),
        "unverified": sum(1 for it in items if it["status"] == "unverified"),
    }
    return {
        "schema_version": SCHEMA_VERSION,
        "board": "muyu",
        "soc": "SM8635",
        "source_mode": source_mode,
        "generated_at": datetime.now(timezone.utc).strftime("%Y-%m-%dT%H:%M:%SZ"),
        "fdt_node_count": len(nodes),
        "summary": counts,
        "items": items,
    }


def render_markdown(report: dict[str, Any]) -> str:
    """Render the 9-item hardware truth report into crisp Markdown."""
    s = report["summary"]
    lines = [
        "# SM8635 (`muyu`) Hardware Truth Dump Report",
        "",
        f"- **Generated (UTC)**: `{report['generated_at']}`",
        f"- **Source Mode**: `{report['source_mode']}`",
        f"- **Capture errors**: {', '.join(report.get('capture_errors', [])) or 'none'}",
        f"- **FDT Nodes Parsed**: `{report['fdt_node_count']}`",
        f"- **Status Summary**: `{s['verified']}` verified / `{s['partial']}` partial / `{s['unverified']}` unverified (total 9)",
        "",
        "| # | Domain | Status | Missing / Unverified Fields |",
        "|---:|---|---|---|",
    ]
    for it in report["items"]:
        miss = ", ".join(it["missing_fields"]) if it["missing_fields"] else "None"
        lines.append(f"| {it['id']} | {it['title']} | `{it['status']}` | {miss} |")

    lines.append("")
    for it in report["items"]:
        lines.append(f"## {it['id']}. {it['title']}")
        lines.append("")
        lines.append(f"- **Status**: `{it['status']}`")
        for k, v in it.items():
            if k in ("id", "key", "title", "status"):
                continue
            rendered = json.dumps(v, ensure_ascii=False) if isinstance(v, (dict, list)) else str(v)
            lines.append(f"- **{k}**: `{rendered}`")
        lines.append("")
    return "\n".join(lines).rstrip() + "\n"


def _write_report(path: Path, text: str) -> None:
    # Replace rather than truncate a pre-existing file with broader permissions.
    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, encoding="utf-8", delete=False) as tmp:
        name = Path(tmp.name)
        try:
            tmp.write(text)
            tmp.close()
            name.replace(path)
        finally:
            name.unlink(missing_ok=True)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Capture and parse all 9 SM8635 (muyu) hardware unknowns into JSON + Markdown."
    )
    parser.add_argument("--adb", action="store_true", help="Capture live data read-only from Android via adb")
    parser.add_argument("--su", action="store_true", help="Wrap adb read-only commands in `su -c` (KernelSU/root)")
    parser.add_argument("--adb-bin", default="adb", help="Path to adb binary (default: adb)")
    parser.add_argument("--adb-target", dest="adb_target", default=None, help="Optional adb transport target ID")
    parser.add_argument("--print-adb-plan", action="store_true", help="Print read-only adb capture commands and exit")
    parser.add_argument("--fdt", type=Path, default=None, help="Path to dumped binary FDT or text DTS")
    parser.add_argument("--sysfs-dump", type=Path, default=None, help="Directory with offline sysfs/dmesg/fdt dump")
    parser.add_argument("--dmesg", type=Path, default=None, help="Optional path to dumped kernel log text")
    parser.add_argument("--sensors-list", type=Path, default=None, help="Optional path to dumped QSH/sensorservice list")
    parser.add_argument("--vendor-dir", type=Path, default=None, help="Optional path to extracted vendor/odm root")
    parser.add_argument("--out", type=Path, default=None, help="Output JSON report path")
    parser.add_argument("--md", type=Path, default=None, help="Output Markdown report path")
    args = parser.parse_args(argv)

    if args.print_adb_plan:
        plan = build_adb_capture_plan(adb_bin=args.adb_bin, target=args.adb_target, use_su=args.su)
        print(json.dumps(plan, ensure_ascii=False, indent=2))
        return 0

    nodes: dict[str, dict[str, bytes]] = {}
    memreserve: list[tuple[int, int]] = []
    dmesg_text = ""
    sensors_text = ""
    modules_symbols = ""
    sysfs_kv: dict[str, str] = {}
    vendor_files: list[str] = []
    vendor_root: Path | None = None
    source_parts: list[str] = []
    capture_errors: list[str] = []

    if not (args.adb or args.fdt or args.sysfs_dump or args.dmesg or args.sensors_list or args.vendor_dir):
        parser.error("provide an offline input or explicitly select --adb")
    if args.su and not args.adb:
        parser.error("--su requires --adb")
    if args.vendor_dir and not args.vendor_dir.is_dir():
        parser.error("--vendor-dir must be a directory")
    inputs = [f for f in (args.fdt, args.dmesg, args.sensors_list) if f]
    if any(out.resolve() == src.resolve() for out in (args.out, args.md) if out for src in inputs):
        parser.error("report must not overwrite an input")
    if args.out and args.md and args.out.resolve() == args.md.resolve():
        parser.error("JSON and Markdown outputs must differ")
    if args.adb:
        source_parts.append("adb+su" if args.su else "adb")
        captured = capture_from_adb(adb_bin=args.adb_bin, target=args.adb_target, use_su=args.su)
        capture_errors = captured["capture_errors"]
        if captured["fdt_blob"] and not args.fdt:
            try:
                nodes, memreserve = parse_fdt_binary(captured["fdt_blob"])
            except (ValueError, struct.error):
                capture_errors.append("fdt: invalid")
        dmesg_text = captured["dmesg"]
        sensors_text = captured["sensors_text"]
        sysfs_kv.update(captured["sysfs_kv"])
        vendor_files.extend(captured["vendor_files"])

    if args.sysfs_dump:
        source_parts.append("sysfs-dump")
        bundle = load_sysfs_dump(args.sysfs_dump)
        if bundle["fdt_path"] and not args.fdt and not nodes:
            nodes, memreserve = load_fdt(bundle["fdt_path"])
        if bundle["dmesg"] and not dmesg_text:
            dmesg_text = bundle["dmesg"]
        if bundle["sensors_text"] and not sensors_text:
            sensors_text = bundle["sensors_text"]
        if bundle.get("modules_symbols") and not modules_symbols:
            modules_symbols = bundle["modules_symbols"]
        sysfs_kv.update(bundle["sysfs_kv"])
        vendor_files.extend(bundle["vendor_files"])
        vendor_root = bundle["vendor_root"]

    if args.fdt:
        source_parts.append("fdt")
        nodes, memreserve = load_fdt(args.fdt)

    if args.dmesg:
        source_parts.append("dmesg")
        dmesg_text = args.dmesg.read_text(encoding="utf-8", errors="replace")

    if args.sensors_list:
        source_parts.append("sensors-list")
        sensors_text = args.sensors_list.read_text(encoding="utf-8", errors="replace")

    if args.vendor_dir:
        source_parts.append("vendor-dir")
        vendor_root = args.vendor_dir
        vendor_files.extend(
            sorted(f.relative_to(args.vendor_dir).as_posix() for f in args.vendor_dir.rglob("*") if f.is_file())
        )

    report = build_truth_report(
        nodes=nodes,
        memreserve=memreserve,
        dmesg=dmesg_text,
        sensors_text=sensors_text,
        sysfs_kv=sysfs_kv,
        vendor_files=vendor_files,
        vendor_root=vendor_root,
        modules_symbols=modules_symbols,
        source_mode="+".join(source_parts) if source_parts else "empty",
    )

    report["capture_errors"] = capture_errors
    json_text = json.dumps(report, ensure_ascii=False, indent=2) + "\n"
    md_text = render_markdown(report)

    if args.out:
        args.out.parent.mkdir(parents=True, exist_ok=True)
        _write_report(args.out, json_text)
    if args.md:
        args.md.parent.mkdir(parents=True, exist_ok=True)
        _write_report(args.md, md_text)
    if not args.out and not args.md:
        sys.stdout.write(json_text)
    return 1 if capture_errors else 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (ValueError, OSError, struct.error) as exc:
        sys.exit(f"Cannot process hardware inputs: {exc}")
