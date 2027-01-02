# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Wire protocol constants, types, and policy mirrors for MuyuDevProxy.

Constants intentionally mirror drivers/common/MuyuDevProxy/DevProxyPolicy.h.
"""
from __future__ import annotations

from dataclasses import dataclass, field
from enum import IntEnum
import json
from typing import Any

ABI_VERSION = 1
UINT64_MAX = (1 << 64) - 1

VALID_WIDTHS = frozenset({1, 2, 4, 8})
SPMI_MAX_SID = 15
SPMI_MAX_PERIPH = 0xFF
SPMI_MAX_BYTES = 8
SPMI_REG_SPACE = 0x100

# External method selectors (matches muyu::devproxy::Selector).
SEL_GET_INFO = 0
SEL_GET_RANGE = 1
SEL_MMIO_READ = 2
SEL_MMIO_WRITE = 3
SEL_SPMI_READ = 4
SEL_RPMH_READ = 5
SEL_GET_AUDIT_STATS = 6

# Range kinds (matches muyu::devproxy::RangeKind).
RANGE_ALLOW_MMIO = 0
RANGE_DENY_DRAM = 1
RANGE_RPMH = 2
RANGE_SPMI = 3

# Range flags (matches muyu::devproxy::RangeFlags).
FLAG_NONE = 0
FLAG_READ_ONLY = 1 << 0
FLAG_RESERVED_MEM = 1 << 1
FLAG_SYSTEM_DRAM = 1 << 2
FLAG_RPMH_TCS = 1 << 3
FLAG_RPMH_CMD_DB = 1 << 4
FLAG_SPMI_CORE = 1 << 5
FLAG_SPMI_CNFG = 1 << 6
FLAG_SPMI_OBSV = 1 << 7

# Gate source flags (matches muyu::devproxy::GateSource).
GATE_NONE = 0
GATE_CONFIG = 1 << 0
GATE_BOOT_ARG = 1 << 1
GATE_ADT_PROP = 1 << 2

# SM8635 (cliffs / muyu, qcom,llcc-v50) strictly read-only LLCC windows.
# Mirrors kSm8635LlccReadOnlyRanges in DevProxyPolicy.h / MuyuGpuLlcc.h.
SM8635_LLCC_BANK0_COMMON_BASE = 0x25034000
SM8635_LLCC_BANK0_COMMON_SIZE = 0x00001000
SM8635_LLCC_BROADCAST_BASE = 0x25800000
SM8635_LLCC_BROADCAST_SIZE = 0x00022000
SM8635_LLCC_READ_ONLY_RANGES = (
    (SM8635_LLCC_BANK0_COMMON_BASE, SM8635_LLCC_BANK0_COMMON_SIZE, "llcc-bank0-common"),
    (SM8635_LLCC_BROADCAST_BASE, SM8635_LLCC_BROADCAST_SIZE, "llcc-broadcast"),
)

# SM8635 (cliffs / muyu) strictly read-only s2idle / PM audit windows.
# Mirrors kSm8635PmReadOnlyRanges and kSm8635RpmhReadOnlyRanges in DevProxyPolicy.h.
SM8635_AOSS_QMP_BASE = 0x0C300000
SM8635_AOSS_QMP_SIZE = 0x00000400
SM8635_IPCC_BASE = 0x00406000
SM8635_IPCC_SIZE = 0x00001000
SM8635_TLMM_BASE = 0x0F100000
SM8635_TLMM_PIN_SIZE = 0x00001000
SM8635_TLMM_WAKE_GPIO80_BASE = SM8635_TLMM_BASE + 80 * SM8635_TLMM_PIN_SIZE
SM8635_TLMM_WAKE_GPIO95_BASE = SM8635_TLMM_BASE + 95 * SM8635_TLMM_PIN_SIZE
SM8635_TLMM_WAKE_GPIO97_BASE = SM8635_TLMM_BASE + 97 * SM8635_TLMM_PIN_SIZE
SM8635_TLMM_WAKE_GPIO99_BASE = SM8635_TLMM_BASE + 99 * SM8635_TLMM_PIN_SIZE
SM8635_TLMM_WAKE_GPIO100_BASE = SM8635_TLMM_BASE + 100 * SM8635_TLMM_PIN_SIZE
SM8635_PM_READ_ONLY_RANGES = (
    (SM8635_AOSS_QMP_BASE, SM8635_AOSS_QMP_SIZE, "aoss-qmp"),
    (SM8635_IPCC_BASE, SM8635_IPCC_SIZE, "ipcc"),
    (SM8635_TLMM_WAKE_GPIO80_BASE, SM8635_TLMM_PIN_SIZE, "tlmm-wake-gpio80"),
    (SM8635_TLMM_WAKE_GPIO95_BASE, SM8635_TLMM_PIN_SIZE, "tlmm-wake-gpio95"),
    (SM8635_TLMM_WAKE_GPIO97_BASE, SM8635_TLMM_PIN_SIZE, "tlmm-wake-gpio97"),
    (SM8635_TLMM_WAKE_GPIO99_BASE, SM8635_TLMM_PIN_SIZE, "tlmm-wake-gpio99"),
    (SM8635_TLMM_WAKE_GPIO100_BASE, SM8635_TLMM_PIN_SIZE, "tlmm-wake-gpio100"),
)

SM8635_APPS_RSC_DRV2_BASE = 0x17A20000
SM8635_APPS_RSC_DRV2_SIZE = 0x00010000
SM8635_RPMH_READ_ONLY_RANGES = (
    (SM8635_APPS_RSC_DRV2_BASE, SM8635_APPS_RSC_DRV2_SIZE, "apps-rsc-drv2"),
)

# SM8635 s2idle round-2 strictly read-only audit windows.
# Mirrors kSm8635S2idleReadOnlyRanges in DevProxyPolicy.h.
SM8635_RPMH_STATS_SRAM_BASE = 0x0C3F0000
SM8635_RPMH_STATS_SRAM_SIZE = 0x00000400
SM8635_PCIE0_ELBI_BASE = 0x60000000
SM8635_PCIE0_ELBI_SIZE = 0x00001000
SM8635_PCIE0_PARF_BASE = 0x01C00000
SM8635_PCIE0_PARF_SIZE = 0x00003000
SM8635_DISP_RSC_DRV0_BASE = 0x0AF20000
SM8635_DISP_RSC_DRV0_SIZE = 0x00004000
SM8635_S2IDLE_READ_ONLY_RANGES = (
    (SM8635_RPMH_STATS_SRAM_BASE, SM8635_RPMH_STATS_SRAM_SIZE, "rpmh-stats-sram"),
    (SM8635_PCIE0_ELBI_BASE, SM8635_PCIE0_ELBI_SIZE, "pcie0-elbi"),
    (SM8635_PCIE0_PARF_BASE, SM8635_PCIE0_PARF_SIZE, "pcie0-parf"),
    (SM8635_DISP_RSC_DRV0_BASE, SM8635_DISP_RSC_DRV0_SIZE, "disp-rsc-drv0"),
)

# SM8635 DPU 10.x strictly read-only cursor / pipe audit windows.
# Mirrors kSm8635DpuReadOnlyRanges in DevProxyPolicy.h / DpuHw.h / DpuCursor.h.
SM8635_DPU_MDSS_TOP_BASE = 0x0AE00000
SM8635_DPU_MDSS_TOP_SIZE = 0x00002000
SM8635_DPU_VIG0_BASE = 0x0AE05000
SM8635_DPU_VIG1_BASE = 0x0AE07000
SM8635_DPU_CTL_BASE = 0x0AE16000
SM8635_DPU_CTL_SIZE = 0x00004000
SM8635_DPU_DMA0_BASE = 0x0AE25000
SM8635_DPU_DMA1_BASE = 0x0AE27000
SM8635_DPU_DMA2_BASE = 0x0AE29000
SM8635_DPU_DMA3_BASE = 0x0AE2B000
SM8635_DPU_DMA4_BASE = 0x0AE2D000
SM8635_DPU_PIPE_SIZE = 0x00001000
SM8635_DPU_LM_BASE = 0x0AE45000
SM8635_DPU_LM_SIZE = 0x00004000
SM8635_DPU_READ_ONLY_RANGES = (
    (SM8635_DPU_MDSS_TOP_BASE, SM8635_DPU_MDSS_TOP_SIZE, "dpu-mdss-top"),
    (SM8635_DPU_VIG0_BASE, SM8635_DPU_PIPE_SIZE, "dpu-vig0"),
    (SM8635_DPU_VIG1_BASE, SM8635_DPU_PIPE_SIZE, "dpu-vig1"),
    (SM8635_DPU_CTL_BASE, SM8635_DPU_CTL_SIZE, "dpu-ctl"),
    (SM8635_DPU_DMA0_BASE, SM8635_DPU_PIPE_SIZE, "dpu-dma0"),
    (SM8635_DPU_DMA1_BASE, SM8635_DPU_PIPE_SIZE, "dpu-dma1"),
    (SM8635_DPU_DMA2_BASE, SM8635_DPU_PIPE_SIZE, "dpu-dma2"),
    (SM8635_DPU_DMA3_BASE, SM8635_DPU_PIPE_SIZE, "dpu-dma3"),
    (SM8635_DPU_DMA4_BASE, SM8635_DPU_PIPE_SIZE, "dpu-dma4"),
    (SM8635_DPU_LM_BASE, SM8635_DPU_LM_SIZE, "dpu-lm"),
)

# SMEM@0x81d00000 sits inside DRAM / reserved-memory carveout and is strictly excluded from MMIO.
SM8635_SMEM_CARVEOUT_BASE = 0x81D00000
SM8635_SMEM_CARVEOUT_SIZE = 0x00200000


class Status(IntEnum):
    OK = 0
    DISABLED = 1
    PERMISSION_DENIED = 2
    INVALID_ARG = 3
    BAD_WIDTH = 4
    UNALIGNED = 5
    OVERFLOW = 6
    DRAM_EXCLUDED = 7
    OUT_OF_RANGE = 8
    READ_ONLY = 9
    NOT_SUPPORTED = 10
    IO_ERROR = 11
    TIMEOUT = 12


class DevProxyError(RuntimeError):
    """Raised when a proxy operation is rejected or fails."""

    def __init__(self, status: Status, message: str = "") -> None:
        self.status = status
        detail = f": {message}" if message else ""
        super().__init__(f"{status.name} ({int(status)}){detail}")


@dataclass(frozen=True)
class RangeEntry:
    kind: int
    base: int
    size: int
    flags: int = FLAG_NONE
    name: str = ""

    def to_dict(self) -> dict[str, Any]:
        return {
            "kind": self.kind,
            "base": self.base,
            "size": self.size,
            "flags": self.flags,
            "name": self.name,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> RangeEntry:
        return cls(
            kind=int(data["kind"]),
            base=int(data["base"]),
            size=int(data["size"]),
            flags=int(data.get("flags", 0)),
            name=str(data.get("name", "")),
        )


def range_fits_u64(addr: int, size: int) -> bool:
    return addr >= 0 and size >= 0 and addr <= UINT64_MAX and size <= (UINT64_MAX - addr)


def ranges_overlap(a_base: int, a_size: int, b_base: int, b_size: int) -> bool:
    if a_size == 0 or b_size == 0:
        return False
    if not range_fits_u64(a_base, a_size) or not range_fits_u64(b_base, b_size):
        return True
    return a_base <= (b_base + b_size - 1) and b_base <= (a_base + a_size - 1)


def is_range_contained(addr: int, size: int, base: int, container_size: int) -> bool:
    if size <= 0 or container_size <= 0:
        return False
    if not range_fits_u64(addr, size) or not range_fits_u64(base, container_size):
        return False
    if addr < base or size > container_size:
        return False
    return (addr - base) <= (container_size - size)


def overlaps_llcc_read_only(addr: int, size: int) -> bool:
    return any(ranges_overlap(addr, size, base, rsize) for base, rsize, _ in SM8635_LLCC_READ_ONLY_RANGES)


def overlaps_static_read_only(addr: int, size: int) -> bool:
    all_ro = (
        SM8635_LLCC_READ_ONLY_RANGES
        + SM8635_PM_READ_ONLY_RANGES
        + SM8635_RPMH_READ_ONLY_RANGES
        + SM8635_DPU_READ_ONLY_RANGES
        + SM8635_S2IDLE_READ_ONLY_RANGES
    )
    return any(ranges_overlap(addr, size, base, rsize) for base, rsize, _ in all_ro)


@dataclass
class PolicyConfig:
    """Client-side mirror of DevProxyPolicy for dry-run validation and mock transport."""

    allow: list[RangeEntry] = field(default_factory=list)
    deny: list[RangeEntry] = field(default_factory=list)
    rpmh: list[RangeEntry] = field(default_factory=list)
    spmi: list[RangeEntry] = field(default_factory=list)
    spmi_ready: bool = True
    enabled: bool = True
    deny_incomplete: bool = False

    def is_deny_ready(self) -> bool:
        return (not self.deny_incomplete) and bool(self.deny)

    def overlaps_deny(self, addr: int, size: int) -> bool:
        return any(ranges_overlap(addr, size, r.base, r.size) for r in self.deny)

    def validate_mmio(self, addr: int, width: int, *, is_write: bool) -> Status:
        if not self.enabled:
            return Status.DISABLED
        if not self.is_deny_ready():
            return Status.DRAM_EXCLUDED
        if width not in VALID_WIDTHS:
            return Status.BAD_WIDTH
        if addr < 0 or addr > UINT64_MAX:
            return Status.OVERFLOW
        if (addr & (width - 1)) != 0:
            return Status.UNALIGNED
        if not range_fits_u64(addr, width):
            return Status.OVERFLOW
        if self.overlaps_deny(addr, width):
            return Status.DRAM_EXCLUDED
        if is_write and overlaps_static_read_only(addr, width):
            return Status.READ_ONLY
        for r in self.allow:
            if is_range_contained(addr, width, r.base, r.size):
                if is_write and (r.flags & FLAG_READ_ONLY):
                    return Status.READ_ONLY
                return Status.OK
        return Status.OUT_OF_RANGE

    def validate_spmi_read(self, sid: int, periph: int, reg: int, count: int) -> Status:
        if not self.enabled:
            return Status.DISABLED
        if not self.is_deny_ready():
            return Status.DRAM_EXCLUDED
        if not self.spmi_ready or not self.spmi:
            return Status.NOT_SUPPORTED
        if not (0 <= sid <= SPMI_MAX_SID) or not (0 <= periph <= SPMI_MAX_PERIPH):
            return Status.INVALID_ARG
        if not (1 <= count <= SPMI_MAX_BYTES):
            return Status.INVALID_ARG
        if not (0 <= reg < SPMI_REG_SPACE) or count > (SPMI_REG_SPACE - reg):
            return Status.OUT_OF_RANGE
        for r in self.spmi:
            if self.overlaps_deny(r.base, r.size):
                return Status.DRAM_EXCLUDED
        return Status.OK

    def validate_rpmh_read(self, addr: int, width: int, *, is_write: bool = False) -> Status:
        if not self.enabled:
            return Status.DISABLED
        if not self.is_deny_ready():
            return Status.DRAM_EXCLUDED
        if is_write:
            return Status.READ_ONLY
        if width not in VALID_WIDTHS:
            return Status.BAD_WIDTH
        if addr < 0 or addr > UINT64_MAX:
            return Status.OVERFLOW
        if (addr & (width - 1)) != 0:
            return Status.UNALIGNED
        if not range_fits_u64(addr, width):
            return Status.OVERFLOW
        for r in self.rpmh:
            if not is_range_contained(addr, width, r.base, r.size):
                continue
            if r.flags & FLAG_RPMH_TCS:
                if self.overlaps_deny(addr, width):
                    return Status.DRAM_EXCLUDED
                if width != 4:
                    return Status.BAD_WIDTH
                return Status.OK
            if r.flags & FLAG_RPMH_CMD_DB:
                return Status.OK
            if self.overlaps_deny(addr, width):
                return Status.DRAM_EXCLUDED
            return Status.OK
        if self.overlaps_deny(addr, width):
            return Status.DRAM_EXCLUDED
        return Status.OUT_OF_RANGE


def encode_message(payload: dict[str, Any]) -> bytes:
    """Encode one newline-delimited JSON protocol frame."""
    if not isinstance(payload, dict):
        raise ValueError("protocol message must be a JSON object")
    return (json.dumps(payload, separators=(",", ":"), sort_keys=True) + "\n").encode("utf-8")


def decode_message(line: bytes | str) -> dict[str, Any]:
    """Decode one newline-delimited JSON protocol frame."""
    raw = line.decode("utf-8") if isinstance(line, (bytes, bytearray)) else line
    raw = raw.strip()
    if not raw:
        raise ValueError("empty protocol frame")
    obj = json.loads(raw)
    if not isinstance(obj, dict):
        raise ValueError("protocol frame must decode to a JSON object")
    return obj
