#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Mathematical zero-overlap verifier for PianoExtraRam.h on Xiaomi Pad 7 Pro (muyu, 12 GB).

Self-contained by default (zero hardcoded local paths): checks every kAllowed[] span against:
  - 2 MiB slab alignment, non-empty size, <= kMaxSlabs (512 slabs = 1 GiB), bank bounds
  - Full containment inside /memory granted intervals (12 GB live FDT snapshot)
  - Zero-byte overlap with every enabled static /reserved-memory node (no-map, reusable, static-other)
  - Zero-byte overlap with UEFI/ramoops/CPU_Vectors/Info_Blk/Kernel/DXE_Heap/splash/XNU-9GiB/12G-top
  - Zero-byte overlap with kNever[] and pairwise between kAllowed[] entries
  - Exact partition of Region0 [0x80000000, 0x100000000) and Region1 [0x880000000, 0x8c0000000)

Optionally pass --fdt <path/to/muyu-live-fdt.dtb> to verify directly against a live binary FDT.
"""
import argparse
import re
import struct
import sys
from pathlib import Path

HEADER = Path(__file__).resolve().parents[1] / "PianoExtraRam.h"
SLAB = 2 << 20
MAX_SLABS = 512
REGION0_BOUNDS = (0x80000000, 0x100000000)
REGION1_BOUNDS = (0x880000000, 0x8c0000000)

# Merged /memory granted intervals from 12 GB muyu live FDT.
GRANTED_12G = [
    (0x0816e0800, 0x081a00000),
    (0x081a40000, 0x081c00000),
    (0x081cf5000, 0x081cff000),
    (0x081f20000, 0x0824a0000),
    (0x082800000, 0x084a00000),
    (0x084c00000, 0x086b00000),
    (0x08a200000, 0x098900000),
    (0x09989c000, 0x099900000),
    (0x09ad80000, 0x09b300000),
    (0x09bb00000, 0x09d400000),
    (0x0a1980000, 0x0d8000000),
    (0x0e34b0000, 0x0ff800000),
    (0x0ffb80000, 0x100000000),
    (0x880000000, 0x8af900000),
    (0x8b0000000, 0x8b7f00000),
    (0x8b8100000, 0x8b9f00000),
    (0x8c0000000, 0xb00000000),
]

# Enabled static /reserved-memory intervals from 12 GB muyu live FDT (no-map, reusable, static-other).
LIVE_RESERVED_12G = [
    (0x080000000, 0x080e00000, "gunyah_hyp_region"),
    (0x080e00000, 0x081200000, "cpusys_vm_region"),
    (0x081200000, 0x0816e0000, "tags_region"),
    (0x0816e0000, 0x0816e0800, "dump_display_region"),
    (0x081a00000, 0x081a40000, "xbl_dtlog_region"),
    (0x081c00000, 0x081c60000, "aop_image_region"),
    (0x081c60000, 0x081c80000, "aop_cmd_db_region"),
    (0x081c80000, 0x081ca0000, "aop_config_region"),
    (0x081ca0000, 0x081ce0000, "tme_crash_dump_region"),
    (0x081ce0000, 0x081ce4000, "tme_log_region"),
    (0x081ce4000, 0x081cf4000, "uefi_log_region"),
    (0x081cf4000, 0x081cf5000, "chipinfo_region"),
    (0x081cff000, 0x081d00000, "secdata_apss_region"),
    (0x081d00000, 0x081f00000, "smem_region"),
    (0x081f00000, 0x081f20000, "adsp_mhi_region"),
    (0x0824a0000, 0x0825a0000, "pvm_fw_region"),
    (0x0825a0000, 0x082600000, "hyp_mem_database_region"),
    (0x082600000, 0x082700000, "global_sync_region"),
    (0x082700000, 0x082800000, "tz_stat_region"),
    (0x082800000, 0x084800000, "qdss_apps_region"),
    (0x084a00000, 0x084c00000, "xbl_ramdump_region"),
    (0x086b00000, 0x08a200000, "dsm_partition_1_region"),
    (0x098900000, 0x098980000, "q6_mpss_dtb_region"),
    (0x098980000, 0x098990000, "ipa_fw_region"),
    (0x098990000, 0x09899a000, "ipa_gsi_region"),
    (0x09899a000, 0x09899c000, "gpu_microcode_region"),
    (0x09899c000, 0x09919c000, "video_region"),
    (0x09919c000, 0x09989c000, "cvp_region"),
    (0x099900000, 0x09ad00000, "cdsp_region"),
    (0x09ad00000, 0x09ad80000, "q6_cdsp_dtb_region"),
    (0x09b300000, 0x09bb00000, "camera_region"),
    (0x09d400000, 0x0a1900000, "adspslpi_region"),
    (0x0a1900000, 0x0a1980000, "q6_adsp_dtb_region"),
    (0x0a7000000, 0x0a7400000, "ramoops_region"),
    (0x0d8000000, 0x0d8040000, "xbl_sc_region"),
    (0x0d8040000, 0x0d8200000, "cpucp_fw_region"),
    (0x0d8200000, 0x0d82e0000, "reserved_region@d8200000"),
    (0x0d82e0000, 0x0d8800000, "qtee_region"),
    (0x0d8800000, 0x0e1bb0000, "tatags_region"),
    (0x0e1bb0000, 0x0e1d40000, "reserved_region@e1bb0000"),
    (0x0e3940000, 0x0e6440000, "splash_region"),
    (0x0f3800000, 0x0f7c00000, "trust_ui_vm_region"),
    (0x0f7c00000, 0x0fc800000, "oem_vm_region"),
    (0x0ff800000, 0x0ffb80000, "llcc_lpi_region"),
]

# Platform/boot exclusions from boards/muyu/muyu.dts, tools/firmware/fw-stage-profile.py, and 9 GiB XNU window.
PLATFORM_RESERVED = [
    (0x080000000, 0x080e00000, "muyu.dts:gunyah-hyp"),
    (0x0a7000000, 0x0a7100000, "muyu.dts:ramoops/FD_Reserved"),
    (0x0a7100000, 0x0a7400000, "muyu.dts:uefi-fd"),
    (0x0a7400000, 0x0a8000000, "fw-stage:CPU_Vectors/Info_Blk-guard"),
    (0x0a8000000, 0x0c0000000, "fw-stage:UEFI-Kernel-bundle"),
    (0x0c0000000, 0x0d3a00000, "fw-stage:UEFI-DXE_Heap"),
    (0x0e3940000, 0x0e6440000, "muyu.dts:framebuffer/splash_region"),
    (0x0ff800000, 0x0ffb80000, "muyu.dts:llcc-lpi"),
    (0x8c0000000, 0xafff00000, "xnu:9GiB-window"),
    (0xafff00000, 0xb00000000, "muyu-12g:top-reserve"),
]


def parse_table(src: str, name: str):
    m = re.search(rf"inline constexpr Span {name}\[\] = \{{(.*?)\n\}};", src, re.S)
    if not m:
        raise ValueError(f"missing table {name} in {HEADER}")
    rows = re.findall(
        r'\{(0x[0-9a-fA-F]+)ull,\s*(0x[0-9a-fA-F]+)ull,\s*(Region[01]),\s*(Use\w+),\s*(\d+),\s*"([^"]+)"\}',
        m.group(1),
    )
    if not rows:
        raise ValueError(f"empty table {name} in {HEADER}")
    return [(int(a, 16), int(b, 16), bank, use, int(stage), label) for a, b, bank, use, stage, label in rows]


def overlaps(a: int, b: int, c: int, d: int) -> bool:
    return a < d and c < b


def merge_intervals(intervals):
    out = []
    for a, b in sorted(intervals):
        if a >= b:
            continue
        if out and out[-1][1] >= a:
            out[-1] = (out[-1][0], max(out[-1][1], b))
        else:
            out.append((a, b))
    return out


def parse_fdt(blob: bytes):
    """Minimal self-contained FDT parser for /memory, /memreserve/, and enabled static /reserved-memory."""
    magic, totalsize, off_struct, off_strings, off_rsvmap, _, _, _, size_strings, size_struct = struct.unpack_from(
        ">10I", blob, 0
    )
    if magic != 0xD00DFEED or totalsize > len(blob) or off_struct + size_struct > totalsize or off_strings + size_strings > totalsize:
        raise ValueError("invalid FDT header")

    memreserve = []
    off = off_rsvmap
    while off + 16 <= totalsize:
        addr, size = struct.unpack_from(">QQ", blob, off)
        off += 16
        if addr == 0 and size == 0:
            break
        if size:
            memreserve.append((addr, addr + size, "memreserve"))

    stack = []
    mem_granted = []
    res_nodes = {}
    off = off_struct
    while off < off_struct + size_struct:
        (tok,) = struct.unpack_from(">I", blob, off)
        off += 4
        if tok == 1:  # FDT_BEGIN_NODE
            end = blob.index(b"\x00", off)
            stack.append(blob[off:end].decode("ascii", "replace"))
            off = (end + 4) & ~3
        elif tok == 2:  # FDT_END_NODE
            stack.pop()
        elif tok == 3:  # FDT_PROP
            plen, nameoff = struct.unpack_from(">II", blob, off)
            off += 8
            nend = blob.index(b"\x00", off_strings + nameoff)
            pname = blob[off_strings + nameoff : nend].decode("ascii", "replace")
            pval = blob[off : off + plen]
            off = (off + plen + 3) & ~3
            if len(stack) == 2 and stack[1].startswith("memory") and pname == "reg":
                if len(pval) % 16 != 0:
                    raise ValueError("/memory reg not multiple of 16 bytes")
                for a, sz in struct.iter_unpack(">QQ", pval):
                    if sz:
                        mem_granted.append((a, a + sz))
            elif len(stack) == 3 and stack[1] == "reserved-memory":
                res_nodes.setdefault(stack[2], {})[pname] = pval
        elif tok == 4:  # FDT_NOP
            continue
        elif tok == 9:  # FDT_END
            break
        else:
            raise ValueError(f"unexpected FDT token {tok}")

    reserved = list(memreserve)
    for node_name, props in res_nodes.items():
        status = props.get("status", b"okay\x00").rstrip(b"\x00").decode("ascii", "replace")
        if status not in ("ok", "okay"):
            continue
        reg = props.get("reg")
        if not reg:
            continue
        if len(reg) % 16 != 0:
            raise ValueError(f"reserved-memory {node_name} reg not multiple of 16 bytes")
        for a, sz in struct.iter_unpack(">QQ", reg):
            if sz:
                reserved.append((a, a + sz, node_name.split("@")[0]))
    return merge_intervals(mem_granted), sorted(reserved)


def verify(allowed, never, granted, live_reserved, source_label: str) -> int:
    errors = []
    if len(allowed) > 16:
        errors.append(f"allowed count {len(allowed)} exceeds kMaxRuns=16")

    all_forbidden = list(live_reserved) + list(PLATFORM_RESERVED)
    for a, b, bank, use, stage, name in allowed:
        if a >= b:
            errors.append(f"{name}: empty range [0x{a:x}, 0x{b:x})")
            continue
        if a % SLAB or b % SLAB:
            errors.append(f"{name}: not 2 MiB-aligned [0x{a:x}, 0x{b:x})")
        if (b - a) // SLAB > MAX_SLABS:
            errors.append(f"{name}: {(b - a) // SLAB} slabs > kMaxSlabs={MAX_SLABS}")
        if use == "UseNone" or stage < 1:
            errors.append(f"{name}: invalid use={use} stage={stage}")
        lo, hi = REGION0_BOUNDS if bank == "Region0" else REGION1_BOUNDS
        if not (lo <= a < b <= hi):
            errors.append(f"{name}: outside {bank} [0x{lo:x}, 0x{hi:x})")
        if not any(ga <= a and b <= gb for ga, gb in granted):
            errors.append(f"{name}: [0x{a:x}, 0x{b:x}) not wholly contained in granted /memory")
        for ra, rb, rname in all_forbidden:
            if overlaps(a, b, ra, rb):
                ov = min(b, rb) - max(a, ra)
                errors.append(f"{name} overlaps {rname} [0x{ra:x}, 0x{rb:x}) by {ov} bytes")
        for na, nb, _, _, _, nname in never:
            if overlaps(a, b, na, nb):
                errors.append(f"{name} overlaps kNever {nname} [0x{na:x}, 0x{nb:x})")

    sorted_allowed = sorted(allowed, key=lambda r: (r[0], r[1]))
    for x, y in zip(sorted_allowed, sorted_allowed[1:]):
        if x[1] > y[0]:
            errors.append(f"allowed overlap: {x[5]} and {y[5]}")

    # Exact bank partition check: kAllowed union kNever == full bank bounds with 0 gaps and 0 overlaps.
    for bank, (lo, hi) in (("Region0", REGION0_BOUNDS), ("Region1", REGION1_BOUNDS)):
        spans = sorted(
            [(a, b, name) for a, b, bk, _, _, name in allowed if bk == bank]
            + [(a, b, name) for a, b, bk, _, _, name in never if bk == bank]
        )
        cur = lo
        for a, b, name in spans:
            if a != cur:
                errors.append(f"{bank} partition break at 0x{cur:x} (next {name} starts 0x{a:x})")
            cur = b
        if cur != hi:
            errors.append(f"{bank} partition ends at 0x{cur:x}, expected 0x{hi:x}")

    r0_mib = sum((b - a) >> 20 for a, b, bk, *_ in allowed if bk == "Region0")
    r1_mib = sum((b - a) >> 20 for a, b, bk, *_ in allowed if bk == "Region1")
    if (r0_mib, r1_mib) != (716, 914):
        errors.append(f"unexpected totals: R0={r0_mib} MiB R1={r1_mib} MiB (expected 716, 914)")

    if errors:
        for e in errors:
            print(f"muyu_extraram_overlap_check: FAIL: {e}", file=sys.stderr)
        return 1

    print(
        f"muyu_extraram_overlap_check: ok ({source_label}; {len(allowed)} allowed runs, "
        f"R0={r0_mib} MiB [{r0_mib // 2} slabs], R1={r1_mib} MiB [{r1_mib // 2} slabs], "
        f"total={r0_mib + r1_mib} MiB [{(r0_mib + r1_mib) // 2} slabs], "
        f"0-byte overlap across {len(all_forbidden)} reserved/platform intervals)"
    )
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fdt", type=Path, help="optional live muyu-live-fdt.dtb to verify directly")
    args = parser.parse_args()

    src = HEADER.read_text()
    allowed = parse_table(src, "kAllowed")
    never = parse_table(src, "kNever")

    if args.fdt is not None:
        granted, live_reserved = parse_fdt(args.fdt.read_bytes())
        return verify(allowed, never, granted, live_reserved, f"live-fdt:{args.fdt.name}")
    return verify(allowed, never, GRANTED_12G, LIVE_RESERVED_12G, "embedded-12g-snapshot")


if __name__ == "__main__":
    sys.exit(main())
