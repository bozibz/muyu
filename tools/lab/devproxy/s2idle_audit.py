# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Clean-room read-only SM8635 s2idle audit helpers for tools/devproxy.

Windows covered:
  - rpmh-stats-sram (0x0c3f0000, size 0x400): qcom,rpmh-stats-v4 SRAM dump & decode
    (ASCII magic tags such as aosd/cxsd/ddr + DDR_STATS magic 0xA1157A75).
  - pcie0-elbi (0x60000000, size 0x1000): DBI+ELBI page (ELBI+0x04 at 0x60000f24,
    PORT_DEBUG0/1 at 0x60000728/0x6000072c). Read ONLY while PCIe0 clocks are up (en0 enabled).
  - pcie0-parf (0x01c00000, size 0x3000): PARF page (PM_STTS +0x24, LTSSM +0x1b0,
    STATUS +0x230). Read ONLY while PCIe0 clocks are up (en0 enabled).
  - disp-rsc-drv0 (0x0af20000, size 0x4000): DISP_RSC DRV-0 header and TCS region
    scan (0x0af21c00..0x0af23fff). Read ONLY while display is lit.
"""
from __future__ import annotations

import struct
from typing import Any

from .client import DevProxyClient

XO_TICKS_PER_SEC = 19_200_000

RPMH_STATS_SRAM_BASE = 0x0C3F0000
RPMH_STATS_SRAM_SIZE = 0x00000400
DDR_STATS_MAGIC = 0xA1157A75
KNOWN_RPMH_TAGS = frozenset({
    "aosd", "cxsd", "ddr ", "ddr\x00", "drc ",
    "adsp", "mpss", "cdsp", "slpi", "wpss", "gpu ", "vpu ", "nspa",
})

PCIE0_DBI_BASE = 0x60000000
PCIE0_PORT_DEBUG0_PA = PCIE0_DBI_BASE + 0x728
PCIE0_PORT_DEBUG1_PA = PCIE0_DBI_BASE + 0x72C
PCIE0_ELBI_BASE_PA = PCIE0_DBI_BASE + 0xF20
PCIE0_ELBI_SYS_CTRL_PA = PCIE0_ELBI_BASE_PA + 0x04

PCIE0_PARF_BASE = 0x01C00000
PCIE0_PARF_PM_STTS_PA = PCIE0_PARF_BASE + 0x24
PCIE0_PARF_LTSSM_PA = PCIE0_PARF_BASE + 0x1B0
PCIE0_PARF_STATUS_PA = PCIE0_PARF_BASE + 0x230

DISP_RSC_DRV0_BASE = 0x0AF20000
DISP_RSC_DRV0_TCS_BASE = 0x0AF21C00
DISP_RSC_DRV0_END = 0x0AF24000


def _is_candidate_tag(word: bytes) -> bool:
    if len(word) != 4:
        return False
    text = word.decode("ascii", errors="ignore")
    if len(text) != 4:
        return False
    if text in KNOWN_RPMH_TAGS:
        return True
    # Conservative ASCII tag heuristic: 3-4 lowercase letters/digits with optional trailing space/NUL.
    stripped = text.rstrip(" \x00")
    return 3 <= len(stripped) <= 4 and all(ch.islower() or ch.isdigit() for ch in stripped)


def dump_rpmh_stats_sram(client: DevProxyClient) -> bytes:
    """Read all 0x400 bytes of rpmh-stats-sram (256 x 32-bit LE reads)."""
    out = bytearray(RPMH_STATS_SRAM_SIZE)
    for off in range(0, RPMH_STATS_SRAM_SIZE, 4):
        val = client.mmio_read(RPMH_STATS_SRAM_BASE + off, 4)
        struct.pack_into("<I", out, off, val & 0xFFFFFFFF)
    return bytes(out)


def decode_rpmh_stats_sram(raw: bytes, *, base: int = RPMH_STATS_SRAM_BASE) -> dict[str, Any]:
    """Scan a 0x400-byte rpmh-stats-sram dump for ASCII magic tags and DDR_STATS magic."""
    if len(raw) % 4 != 0:
        raise ValueError("rpmh-stats-sram dump length must be a multiple of 4 bytes")
    entries: list[dict[str, Any]] = []
    ddr_stats_offsets: list[dict[str, Any]] = []
    for off in range(0, len(raw), 4):
        u32 = struct.unpack_from("<I", raw, off)[0]
        if u32 == DDR_STATS_MAGIC:
            ddr_stats_offsets.append({
                "offset": off,
                "addr": hex(base + off),
                "magic": hex(u32),
            })
        tag_bytes = raw[off:off + 4]
        if _is_candidate_tag(tag_bytes):
            tag = tag_bytes.decode("ascii")
            rec: dict[str, Any] = {
                "offset": off,
                "addr": hex(base + off),
                "tag": tag,
                "raw_u32": hex(u32),
            }
            if off + 0x20 <= len(raw):
                count = struct.unpack_from("<I", raw, off + 0x04)[0]
                last_entered = struct.unpack_from("<Q", raw, off + 0x08)[0]
                last_exited = struct.unpack_from("<Q", raw, off + 0x10)[0]
                accum = struct.unpack_from("<Q", raw, off + 0x18)[0]
                rec.update({
                    "count": count,
                    "last_entered_at": last_entered,
                    "last_exited_at": last_exited,
                    "accumulated_ticks": accum,
                    "accumulated_s": round(accum / XO_TICKS_PER_SEC, 6),
                })
            entries.append(rec)
    non_zero_words = sum(
        1 for off in range(0, len(raw), 4) if struct.unpack_from("<I", raw, off)[0] != 0
    )
    return {
        "base": hex(base),
        "size": len(raw),
        "non_zero_words": non_zero_words,
        "ddr_stats_magic_hits": ddr_stats_offsets,
        "entries": entries,
    }


def read_pcie0_elbi(client: DevProxyClient) -> dict[str, Any]:
    """Read PCIe0 ELBI/DBI and PARF link state (ONLY while en0 / PCIe0 clocks are up)."""
    port_dbg0 = client.mmio_read(PCIE0_PORT_DEBUG0_PA, 4)
    port_dbg1 = client.mmio_read(PCIE0_PORT_DEBUG1_PA, 4)
    elbi_00 = client.mmio_read(PCIE0_ELBI_BASE_PA, 4)
    elbi_04 = client.mmio_read(PCIE0_ELBI_SYS_CTRL_PA, 4)
    parf_pm_stts = client.mmio_read(PCIE0_PARF_PM_STTS_PA, 4)
    parf_ltssm = client.mmio_read(PCIE0_PARF_LTSSM_PA, 4)
    parf_status = client.mmio_read(PCIE0_PARF_STATUS_PA, 4)
    return {
        "warning": "Read ONLY while PCIe0 clocks are up (en0 enabled).",
        "dbi_port_debug0": {"addr": hex(PCIE0_PORT_DEBUG0_PA), "value": hex(port_dbg0), "ltssm_low6": hex(port_dbg0 & 0x3F)},
        "dbi_port_debug1": {"addr": hex(PCIE0_PORT_DEBUG1_PA), "value": hex(port_dbg1), "link_up": bool(port_dbg1 & (1 << 4))},
        "elbi_plus_00": {"addr": hex(PCIE0_ELBI_BASE_PA), "value": hex(elbi_00)},
        "elbi_plus_04": {"addr": hex(PCIE0_ELBI_SYS_CTRL_PA), "value": hex(elbi_04), "bit4_pme_turn_off": bool(elbi_04 & (1 << 4))},
        "parf_pm_stts": {"addr": hex(PCIE0_PARF_PM_STTS_PA), "value": hex(parf_pm_stts)},
        "parf_ltssm": {"addr": hex(PCIE0_PARF_LTSSM_PA), "value": hex(parf_ltssm), "state": hex(parf_ltssm & 0x3F), "enabled": bool(parf_ltssm & (1 << 8))},
        "parf_status": {"addr": hex(PCIE0_PARF_STATUS_PA), "value": hex(parf_status)},
    }


def _detect_tcs_stride(nonzero_offsets: list[int]) -> list[dict[str, Any]]:
    """Suggest candidate TCS slot strides from non-zero offsets relative to 0x0af21c00."""
    if len(nonzero_offsets) < 2:
        return []
    offs = sorted(set(nonzero_offsets))
    candidates: list[dict[str, Any]] = []
    # Check common Qualcomm RSC TCS strides (0x100..0x400 in 0x10 increments, plus exact diffs).
    seen: set[int] = set()
    for i in range(1, len(offs)):
        diff = offs[i] - offs[0]
        if 0x40 <= diff <= 0x800 and diff % 0x10 == 0 and diff not in seen:
            seen.add(diff)
            aligned_hits = sum(1 for o in offs if (o - offs[0]) % diff == 0)
            if aligned_hits >= 2:
                max_slot = max((o - offs[0]) // diff for o in offs if (o - offs[0]) % diff == 0)
                candidates.append({
                    "base_offset": hex(offs[0]),
                    "stride": hex(diff),
                    "aligned_hits": aligned_hits,
                    "estimated_slots": max_slot + 1,
                })
    candidates.sort(key=lambda c: (-c["aligned_hits"], int(c["stride"], 16)))
    return candidates[:5]


def scan_disp_rsc_drv0(
    client: DevProxyClient,
    *,
    start: int = DISP_RSC_DRV0_TCS_BASE,
    end: int = DISP_RSC_DRV0_END,
) -> dict[str, Any]:
    """Read DISP_RSC DRV-0 header and scan TCS window (ONLY while display is lit)."""
    if start < DISP_RSC_DRV0_BASE or end > DISP_RSC_DRV0_END or start >= end or ((end - start) % 4) != 0:
        raise ValueError("scan range must be 4-byte aligned within 0x0af20000..0x0af24000")
    header = {
        hex(DISP_RSC_DRV0_BASE + off): hex(client.mmio_read(DISP_RSC_DRV0_BASE + off, 4))
        for off in (0x00, 0x04, 0x08, 0x0C)
    }
    nonzero: list[dict[str, Any]] = []
    nonzero_rel_offsets: list[int] = []
    for addr in range(start, end, 4):
        val = client.mmio_read(addr, 4)
        if val != 0:
            rel = addr - start
            nonzero_rel_offsets.append(rel)
            nonzero.append({"addr": hex(addr), "offset": hex(rel), "value": hex(val)})
    return {
        "warning": "Read ONLY while display is lit (DISPCC clocks/power up).",
        "base": hex(DISP_RSC_DRV0_BASE),
        "scan_start": hex(start),
        "scan_end": hex(end),
        "header": header,
        "nonzero_count": len(nonzero),
        "nonzero_words": nonzero,
        "stride_candidates": _detect_tcs_stride(nonzero_rel_offsets),
    }
