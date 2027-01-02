// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable policy, ABI, and validation contract for MuyuDevProxy.
// Zero IOKit/kernel dependencies so the exact same rules compile into the kext
// and into ASan/UBSan host unit tests.
#ifndef MUYU_DEVPROXY_POLICY_H
#define MUYU_DEVPROXY_POLICY_H

#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <stdio.h>
#include <string.h>
#endif

namespace muyu::devproxy {

constexpr uint32_t kAbiVersion = 1u;
constexpr uint32_t kMaxAllowRanges = 256u;
constexpr uint32_t kMaxDenyRanges = 64u;
constexpr uint32_t kMaxRpmhRanges = 16u;
constexpr uint32_t kMaxSpmiWindows = 4u;
constexpr uint32_t kMaxRangeName = 48u;
constexpr uint32_t kSpmiMaxSid = 15u;
constexpr uint32_t kSpmiMaxPeriph = 0xffu;
constexpr uint32_t kSpmiMaxBytes = 8u;
constexpr uint32_t kSpmiRegSpace = 0x100u;

// SM8635 (cliffs / muyu, qcom,llcc-v50) read-only LLCC windows.
// Kept in lockstep with drivers/soc/gpu/package/MuyuGpuLlcc.h.
constexpr uint64_t kSm8635LlccBank0CommonBase = 0x25034000ULL;
constexpr uint64_t kSm8635LlccBank0CommonSize = 0x00001000ULL;
constexpr uint64_t kSm8635LlccBroadcastBase = 0x25800000ULL;
constexpr uint64_t kSm8635LlccBroadcastSize = 0x00022000ULL;

// SM8635 (cliffs / muyu) read-only s2idle / PM audit windows.
// Only repo/DT-verified non-DRAM MMIO bases are listed here:
//   - aoss-qmp: MuyuAdspHw.h (MUYU_ADSP_AOSS 0x0c300000, size 0x400)
//   - ipcc: MuyuAdspHw.h (MUYU_ADSP_IPCC 0x00406000)
//   - tlmm-wake-gpio*: board.toml / TouchBoardMuyu.h / PianoIrq.h (base 0x0f100000, stride 0x1000).
//     Exposes ONLY candidate wake/button pins (80, 95, 97, 99, 100); reserved GPIOs 8..11 and 56..60
//     are strictly excluded (never read or mapped).
// Excluded intentionally (documented in):
//   - SMEM (0x81d00000, 0x200000): inside DRAM / reserved-memory carveout; never bypass deny[].
//   - aop_cmd_db (0x81c60000, 0x20000): inside DRAM carveout; kSelRpmhRead only when declared in DT.
//   - PDC (0x0b220000, spi_cfg conflict 0x174000f0 vs 0x164400f0):
//     unverified on live SM8635 FDT; omitted to avoid faulting on provisional addresses.
//   - PMK8550 PON/RTC/SDAM2: SPMI SID 0 peripherals (not MMIO); use kSelSpmiRead.
constexpr uint64_t kSm8635AossQmpBase = 0x0c300000ULL;
constexpr uint64_t kSm8635AossQmpSize = 0x00000400ULL;
constexpr uint64_t kSm8635IpccBase = 0x00406000ULL;
constexpr uint64_t kSm8635IpccSize = 0x00001000ULL;
constexpr uint64_t kSm8635TlmmBase = 0x0f100000ULL;
constexpr uint64_t kSm8635TlmmPinSize = 0x00001000ULL;
constexpr uint64_t kSm8635TlmmWakeGpio80Base = kSm8635TlmmBase + 80ULL * kSm8635TlmmPinSize;
constexpr uint64_t kSm8635TlmmWakeGpio95Base = kSm8635TlmmBase + 95ULL * kSm8635TlmmPinSize;
constexpr uint64_t kSm8635TlmmWakeGpio97Base = kSm8635TlmmBase + 97ULL * kSm8635TlmmPinSize;
constexpr uint64_t kSm8635TlmmWakeGpio99Base = kSm8635TlmmBase + 99ULL * kSm8635TlmmPinSize;
constexpr uint64_t kSm8635TlmmWakeGpio100Base = kSm8635TlmmBase + 100ULL * kSm8635TlmmPinSize;

// SM8635 apps_rsc DRV-2 (muyu-sm8635-rpmh-drv2-pa.patch / MuyuAdspHw.h / BtHw.h / VideoHw.h / WifiHw.h).
// Exposed strictly as 32-bit read-only via kSelRpmhRead (kFlagRpmhTcs | kFlagReadOnly) and write-blocked in MMIO.
constexpr uint64_t kSm8635AppsRscDrv2Base = 0x17a20000ULL;
constexpr uint64_t kSm8635AppsRscDrv2Size = 0x00010000ULL;

// SM8635 s2idle round-2 strictly read-only audit windows:
//   - rpmh-stats-sram: qcom,rpmh-stats-v4 SRAM (0x0c3f0000, 0x400 bytes).
//   - pcie0-elbi: 4 KiB DBI+ELBI page (WifiHw.h kDbi=0x60000000, kDbiBytes=0x1000;
//     contains ELBI at 0x60000f20+0xa8, ELBI+0x04 at 0x60000f24, PORT_DEBUG0/1 at 0x60000728/0x6000072c).
//     Safe to read ONLY while PCIe0 clocks are up (en0 enabled).
//   - pcie0-parf: PCIe0 PARF window (board.toml qcom,pcie@1c00000, WifiHw.h kParf=0x01c00000,
//     kParfBytes=0x3000; contains PARF+0x1b0 LTSSM [5:0], +0x24 PM_STTS, +0x230 STATUS).
//     Safe to read ONLY while PCIe0 clocks are up (en0 enabled).
//   - disp-rsc-drv0: DISP_RSC DRV-0 window (0x0af20000..0x0af23fff, incl. tcs-offset=0x1c00..).
//     Safe to read ONLY while display is lit.
constexpr uint64_t kSm8635RpmhStatsSramBase = 0x0c3f0000ULL;
constexpr uint64_t kSm8635RpmhStatsSramSize = 0x00000400ULL;
constexpr uint64_t kSm8635Pcie0ElbiBase = 0x60000000ULL;
constexpr uint64_t kSm8635Pcie0ElbiSize = 0x00001000ULL;
constexpr uint64_t kSm8635Pcie0ParfBase = 0x01c00000ULL;
constexpr uint64_t kSm8635Pcie0ParfSize = 0x00003000ULL;
constexpr uint64_t kSm8635DispRscDrv0Base = 0x0af20000ULL;
constexpr uint64_t kSm8635DispRscDrv0Size = 0x00004000ULL;

// SM8635 (cliffs / muyu) UFS PHY & clock/power strictly read-only audit windows.
// Kept in lockstep with drivers/soc/ufs/Muyu.h.
// Note: Reading ufs-phy-ro (0x01d80000..0x01d81fff) is safe ONLY while
// gcc_ufs_mem_phy_gdsc (0x0019e000 bit 31), gcc_ufs_phy_phy_aux_clk (0x001770b0 bit 0=1, bit 31=0),
// and tcsr_ufs_clkref_en (0x01ff1110 bit 0=1) are verified active.
constexpr uint64_t kSm8635UfsPhyRoBase = 0x01d80000ULL;
constexpr uint64_t kSm8635UfsPhyRoSize = 0x00002000ULL;
constexpr uint64_t kSm8635UfsGccRoBase = 0x00177000ULL;
constexpr uint64_t kSm8635UfsGccRoSize = 0x00001000ULL;
constexpr uint64_t kSm8635UfsMemPhyGdscRoBase = 0x0019e000ULL;
constexpr uint64_t kSm8635UfsMemPhyGdscRoSize = 0x00001000ULL;
constexpr uint64_t kSm8635UfsTcsrClkrefRoBase = 0x01ff1000ULL;
constexpr uint64_t kSm8635UfsTcsrClkrefRoSize = 0x00001000ULL;

// SM8635 DPU 10.x read-only cursor / pipe audit windows.
// Kept in lockstep with drivers/soc/display/PianoDpu/DpuHw.h (kMdss 0x0ae00000, kMdp 0x0ae01000)
// and DpuCursor.h (PE_OVERRIDE +0x38, SW_PIX_EXT 0x100/0x110/0x120, QoS 0x60/0x64/0x74/0x78/0x134,
// LM blend op/const alpha, CTL_LAYER* / FETCH_ACTIVE).
constexpr uint64_t kSm8635DpuMdssTopBase = 0x0ae00000ULL;
constexpr uint64_t kSm8635DpuMdssTopSize = 0x00002000ULL;  // MDSS top (0x0ae00000) + DPU top (0x0ae01000)
constexpr uint64_t kSm8635DpuVig0Base = 0x0ae05000ULL;     // kMdp + 0x04000
constexpr uint64_t kSm8635DpuVig1Base = 0x0ae07000ULL;     // kMdp + 0x06000
constexpr uint64_t kSm8635DpuCtlBase = 0x0ae16000ULL;      // kMdp + 0x15000 (CTL0..3)
constexpr uint64_t kSm8635DpuCtlSize = 0x00004000ULL;
constexpr uint64_t kSm8635DpuDma0Base = 0x0ae25000ULL;     // kMdp + 0x24000
constexpr uint64_t kSm8635DpuDma1Base = 0x0ae27000ULL;     // kMdp + 0x26000
constexpr uint64_t kSm8635DpuDma2Base = 0x0ae29000ULL;     // kMdp + 0x28000
constexpr uint64_t kSm8635DpuDma3Base = 0x0ae2b000ULL;     // kMdp + 0x2a000
constexpr uint64_t kSm8635DpuDma4Base = 0x0ae2d000ULL;     // kMdp + 0x2c000
constexpr uint64_t kSm8635DpuPipeSize = 0x00001000ULL;
constexpr uint64_t kSm8635DpuLmBase = 0x0ae45000ULL;       // kMdp + 0x44000 (LM0..3)
constexpr uint64_t kSm8635DpuLmSize = 0x00004000ULL;

struct StaticReadOnlyRange {
  uint64_t base;
  uint64_t size;
  const char *name;
};

constexpr StaticReadOnlyRange kSm8635LlccReadOnlyRanges[] = {
    {kSm8635LlccBank0CommonBase, kSm8635LlccBank0CommonSize, "llcc-bank0-common"},
    {kSm8635LlccBroadcastBase, kSm8635LlccBroadcastSize, "llcc-broadcast"},
};

constexpr StaticReadOnlyRange kSm8635PmReadOnlyRanges[] = {
    {kSm8635AossQmpBase, kSm8635AossQmpSize, "aoss-qmp"},
    {kSm8635IpccBase, kSm8635IpccSize, "ipcc"},
    {kSm8635TlmmWakeGpio80Base, kSm8635TlmmPinSize, "tlmm-wake-gpio80"},
    {kSm8635TlmmWakeGpio95Base, kSm8635TlmmPinSize, "tlmm-wake-gpio95"},
    {kSm8635TlmmWakeGpio97Base, kSm8635TlmmPinSize, "tlmm-wake-gpio97"},
    {kSm8635TlmmWakeGpio99Base, kSm8635TlmmPinSize, "tlmm-wake-gpio99"},
    {kSm8635TlmmWakeGpio100Base, kSm8635TlmmPinSize, "tlmm-wake-gpio100"},
};

constexpr StaticReadOnlyRange kSm8635RpmhReadOnlyRanges[] = {
    {kSm8635AppsRscDrv2Base, kSm8635AppsRscDrv2Size, "apps-rsc-drv2"},
};

constexpr StaticReadOnlyRange kSm8635S2idleReadOnlyRanges[] = {
    {kSm8635RpmhStatsSramBase, kSm8635RpmhStatsSramSize, "rpmh-stats-sram"},
    {kSm8635Pcie0ElbiBase, kSm8635Pcie0ElbiSize, "pcie0-elbi"},
    {kSm8635Pcie0ParfBase, kSm8635Pcie0ParfSize, "pcie0-parf"},
    {kSm8635DispRscDrv0Base, kSm8635DispRscDrv0Size, "disp-rsc-drv0"},
};

constexpr StaticReadOnlyRange kSm8635UfsReadOnlyRanges[] = {
    {kSm8635UfsPhyRoBase, kSm8635UfsPhyRoSize, "ufs-phy-ro"},
    {kSm8635UfsGccRoBase, kSm8635UfsGccRoSize, "ufs-gcc-ro"},
    {kSm8635UfsMemPhyGdscRoBase, kSm8635UfsMemPhyGdscRoSize, "ufs-mem-phy-gdsc-ro"},
    {kSm8635UfsTcsrClkrefRoBase, kSm8635UfsTcsrClkrefRoSize, "ufs-tcsr-clkref-ro"},
};

constexpr StaticReadOnlyRange kSm8635DpuReadOnlyRanges[] = {
    {kSm8635DpuMdssTopBase, kSm8635DpuMdssTopSize, "dpu-mdss-top"},
    {kSm8635DpuVig0Base, kSm8635DpuPipeSize, "dpu-vig0"},
    {kSm8635DpuVig1Base, kSm8635DpuPipeSize, "dpu-vig1"},
    {kSm8635DpuCtlBase, kSm8635DpuCtlSize, "dpu-ctl"},
    {kSm8635DpuDma0Base, kSm8635DpuPipeSize, "dpu-dma0"},
    {kSm8635DpuDma1Base, kSm8635DpuPipeSize, "dpu-dma1"},
    {kSm8635DpuDma2Base, kSm8635DpuPipeSize, "dpu-dma2"},
    {kSm8635DpuDma3Base, kSm8635DpuPipeSize, "dpu-dma3"},
    {kSm8635DpuDma4Base, kSm8635DpuPipeSize, "dpu-dma4"},
    {kSm8635DpuLmBase, kSm8635DpuLmSize, "dpu-lm"},
};

inline bool isReadOnlyLlccName(const char *name)
{
  if (!name || name[0] == '\0') return false;
  return strncmp(name, "cache-controller", 16) == 0 ||
         strncmp(name, "llcc-bank0-common", 17) == 0 ||
         strncmp(name, "llcc-broadcast", 14) == 0;
}

inline bool isReadOnlyAuditName(const char *name)
{
  if (!name || name[0] == '\0') return false;
  return isReadOnlyLlccName(name) ||
         strncmp(name, "aoss-qmp", 8) == 0 ||
         strncmp(name, "ipcc", 4) == 0 ||
         strncmp(name, "tlmm-wake-", 10) == 0 ||
         strncmp(name, "apps-rsc", 8) == 0 ||
         strncmp(name, "rsc@", 4) == 0 ||
         strncmp(name, "dpu-", 4) == 0 ||
         strncmp(name, "mdss_mdp", 8) == 0 ||
         strncmp(name, "mdss-audit", 10) == 0 ||
         strncmp(name, "rpmh-stats", 10) == 0 ||
         strncmp(name, "pcie0-elbi", 10) == 0 ||
         strncmp(name, "pcie0-parf", 10) == 0 ||
         strncmp(name, "disp-rsc", 8) == 0 ||
         strncmp(name, "ufs-phy-ro", 10) == 0 ||
         strncmp(name, "ufs-gcc-ro", 10) == 0 ||
         strncmp(name, "ufs-mem-phy-gdsc-ro", 19) == 0 ||
         strncmp(name, "ufs-tcsr-clkref-ro", 18) == 0;
}

// External method selectors for MuyuDevProxyUserClient.
enum Selector : uint32_t {
  kSelGetInfo = 0,
  kSelGetRange = 1,
  kSelMmioRead = 2,
  kSelMmioWrite = 3,
  kSelSpmiRead = 4,
  kSelRpmhRead = 5,
  kSelGetAuditStats = 6,
  kSelCount = 7,
};

// Range table kinds (used by kSelGetRange and policy checks).
enum RangeKind : uint32_t {
  kRangeAllowMmio = 0,
  kRangeDenyDram = 1,
  kRangeRpmh = 2,
  kRangeSpmi = 3,
};

// Per-range flags.
enum RangeFlags : uint32_t {
  kFlagNone = 0u,
  kFlagReadOnly = 1u << 0,
  kFlagReservedMem = 1u << 1,
  kFlagSystemDram = 1u << 2,
  kFlagRpmhTcs = 1u << 3,
  kFlagRpmhCmdDb = 1u << 4,
  kFlagSpmiCore = 1u << 5,
  kFlagSpmiCnfg = 1u << 6,
  kFlagSpmiObsv = 1u << 7,
};

// Activation source bits reported by kSelGetInfo.
enum GateSource : uint32_t {
  kGateNone = 0u,
  kGateConfig = 1u << 0,     // Misc.Debug.DevProxy=true (MuyuConfig::get when wired)
  kGateBootArg = 1u << 1,    // muyu-devproxy=1 or Misc.Debug.DevProxy=true boot-arg
  kGateAdtProp = 1u << 2,    // /chosen devproxy=1 ADT property
};

enum class Status : int32_t {
  Ok = 0,
  Disabled = 1,
  PermissionDenied = 2,
  InvalidArg = 3,
  BadWidth = 4,
  Unaligned = 5,
  Overflow = 6,
  DramExcluded = 7,
  OutOfRange = 8,
  ReadOnly = 9,
  NotSupported = 10,
  IoError = 11,
  Timeout = 12,
};

inline const char *statusName(Status s)
{
  switch (s) {
    case Status::Ok: return "ok";
    case Status::Disabled: return "disabled";
    case Status::PermissionDenied: return "permission-denied";
    case Status::InvalidArg: return "invalid-arg";
    case Status::BadWidth: return "bad-width";
    case Status::Unaligned: return "unaligned";
    case Status::Overflow: return "overflow";
    case Status::DramExcluded: return "dram-excluded";
    case Status::OutOfRange: return "out-of-range";
    case Status::ReadOnly: return "read-only";
    case Status::NotSupported: return "not-supported";
    case Status::IoError: return "io-error";
    case Status::Timeout: return "timeout";
  }
  return "unknown";
}

struct Range {
  uint64_t base = 0;
  uint64_t size = 0;
  uint32_t flags = kFlagNone;
  uint32_t reserved = 0;
  char name[kMaxRangeName] = {};
};

struct InfoOut {
  uint32_t abiVersion = kAbiVersion;
  uint32_t gateSources = kGateNone;
  uint32_t allowCount = 0;
  uint32_t denyCount = 0;
  uint32_t rpmhCount = 0;
  uint32_t spmiCount = 0;
  uint32_t spmiReady = 0;
  uint32_t denyIncomplete = 0;
};

struct RangeOut {
  uint32_t kind = 0;
  uint32_t flags = 0;
  uint64_t base = 0;
  uint64_t size = 0;
  char name[kMaxRangeName] = {};
};

struct MmioReq {
  uint64_t addr = 0;
  uint64_t value = 0;
  uint32_t width = 0;
  uint32_t reserved = 0;
};

struct MmioResp {
  int32_t status = 0;
  uint32_t reserved = 0;
  uint64_t value = 0;
};

struct SpmiReadReq {
  uint32_t slaveId = 0;
  uint32_t periph = 0;
  uint32_t reg = 0;
  uint32_t byteCount = 0;
};

struct SpmiReadResp {
  int32_t status = 0;
  uint32_t spmiStatus = 0;
  uint8_t data[kSpmiMaxBytes] = {};
};

struct RpmhReadReq {
  uint64_t addr = 0;
  uint32_t width = 0;
  uint32_t reserved = 0;
};

struct RpmhReadResp {
  int32_t status = 0;
  uint32_t reserved = 0;
  uint64_t value = 0;
};

struct AuditStats {
  uint64_t mmioReads = 0;
  uint64_t mmioWrites = 0;
  uint64_t spmiReads = 0;
  uint64_t rpmhReads = 0;
  uint64_t deniedCount = 0;
};

struct AuditEntry {
  uint64_t addr = 0;
  uint64_t value = 0;
  uint32_t width = 0;
  uint32_t pid = 0;
  uint32_t uid = 0;
  int32_t status = 0;
  const char *op = "mmio-write";
};

inline void copyName(char dst[kMaxRangeName], const char *src)
{
  if (!dst) return;
  dst[0] = '\0';
  if (!src) return;
  size_t i = 0;
  while (i + 1u < kMaxRangeName && src[i] != '\0') {
    dst[i] = src[i];
    ++i;
  }
  dst[i] = '\0';
}

inline bool isValidWidth(uint32_t width)
{
  return width == 1u || width == 2u || width == 4u || width == 8u;
}

// Overflow-safe check that `addr + size` does not wrap past UINT64_MAX.
// Guarantees `addr + size >= addr` in 64-bit arithmetic (strict fail-closed).
inline bool rangeFits64(uint64_t addr, uint64_t size)
{
  return size <= (UINT64_MAX - addr);
}

// Overflow-safe half-open interval overlap: [aBase, aBase+aSize) vs [bBase, bBase+bSize).
// Returns true if either interval is invalid/overflowing (fail-closed) when non-empty.
inline bool rangesOverlap(uint64_t aBase, uint64_t aSize, uint64_t bBase, uint64_t bSize)
{
  if (aSize == 0u || bSize == 0u) return false;
  if (!rangeFits64(aBase, aSize) || !rangeFits64(bBase, bSize)) return true;
  const uint64_t aLast = aBase + (aSize - 1u);
  const uint64_t bLast = bBase + (bSize - 1u);
  return aBase <= bLast && bBase <= aLast;
}

inline bool overlapsLlccReadOnly(uint64_t addr, uint64_t size)
{
  for (const auto &r : kSm8635LlccReadOnlyRanges) {
    if (rangesOverlap(addr, size, r.base, r.size)) return true;
  }
  return false;
}

inline bool overlapsStaticReadOnly(uint64_t addr, uint64_t size)
{
  if (overlapsLlccReadOnly(addr, size)) return true;
  for (const auto &r : kSm8635PmReadOnlyRanges) {
    if (rangesOverlap(addr, size, r.base, r.size)) return true;
  }
  for (const auto &r : kSm8635RpmhReadOnlyRanges) {
    if (rangesOverlap(addr, size, r.base, r.size)) return true;
  }
  for (const auto &r : kSm8635DpuReadOnlyRanges) {
    if (rangesOverlap(addr, size, r.base, r.size)) return true;
  }
  for (const auto &r : kSm8635S2idleReadOnlyRanges) {
    if (rangesOverlap(addr, size, r.base, r.size)) return true;
  }
  for (const auto &r : kSm8635UfsReadOnlyRanges) {
    if (rangesOverlap(addr, size, r.base, r.size)) return true;
  }
  return false;
}

// Overflow-safe half-open containment: [addr, addr+size) subset of [base, base+containerSize).
inline bool isRangeContained(uint64_t addr, uint64_t size, uint64_t base, uint64_t containerSize)
{
  if (size == 0u || containerSize == 0u) return false;
  if (!rangeFits64(addr, size) || !rangeFits64(base, containerSize)) return false;
  if (addr < base || size > containerSize) return false;
  return (addr - base) <= (containerSize - size);
}

// Compute activation gate bitmask.
// Enables ONLY when at least one explicit devproxy flag is true.
inline uint32_t evaluateGateSources(bool configEnabled,
                                    uint32_t bootArgAlias,
                                    bool bootArgConfigTrue,
                                    bool adtPropEnabled)
{
  uint32_t mask = kGateNone;
  if (configEnabled) mask |= kGateConfig;
  if (bootArgAlias != 0u || bootArgConfigTrue) mask |= kGateBootArg;
  if (adtPropEnabled) mask |= kGateAdtProp;
  return mask;
}

inline bool isEnabled(uint32_t gateSources)
{
  return gateSources != kGateNone;
}

// Strict case-insensitive ASCII check for explicit boolean true strings ("1", "true").
inline bool isTrueString(const char *s, size_t maxLen = 32u)
{
  if (!s || maxLen == 0u) return false;
  auto lower = [](char c) -> char {
    return (c >= 'A' && c <= 'Z') ? char(c + ('a' - 'A')) : c;
  };
  auto eq = [&](const char *lit) -> bool {
    size_t i = 0;
    while (i < maxLen && lit[i] != '\0' && s[i] != '\0') {
      if (lower(s[i]) != lit[i]) return false;
      ++i;
    }
    return lit[i] == '\0' && (i == maxLen || s[i] == '\0');
  };
  return eq("1") || eq("true");
}

inline Status checkPrivilege(bool hasAdminPrivilege)
{
  return hasAdminPrivilege ? Status::Ok : Status::PermissionDenied;
}

// Parse a NUL-separated DT `reg-names` property and return the unique index
// matching `target`. Returns -1 if absent, -2 if ambiguous (duplicate entry).
inline int findDtRegNameIndex(const uint8_t *regNames, size_t byteLen, const char *target)
{
  if (!regNames || byteLen == 0u || !target || target[0] == '\0') return -1;
  const size_t targetLen = strlen(target);
  int found = -1;
  int idx = 0;
  size_t off = 0u;
  while (off < byteLen) {
    size_t end = off;
    while (end < byteLen && regNames[end] != 0u) ++end;
    const size_t len = end - off;
    if (len == targetLen && memcmp(regNames + off, target, targetLen) == 0) {
      if (found >= 0) return -2;  // ambiguous duplicate
      found = idx;
    }
    if (end == byteLen) break;  // trailing entry without NUL
    off = end + 1u;
    ++idx;
  }
  return found;
}

struct SpmiWindowIndices {
  int core = -1;
  int cnfg = -1;
  int obsv = -1;
  bool ok = false;
};

// Resolve Qualcomm SPMI PMIC arbiter v7 `reg-names` ("core", "cnfg", "obsrvr").
// Fails closed (ok=false) if any name is missing, duplicated, or shares an index.
inline SpmiWindowIndices resolveSpmiRegNames(const uint8_t *regNames, size_t byteLen)
{
  SpmiWindowIndices res{};
  res.core = findDtRegNameIndex(regNames, byteLen, "core");
  res.cnfg = findDtRegNameIndex(regNames, byteLen, "cnfg");
  res.obsv = findDtRegNameIndex(regNames, byteLen, "obsrvr");
  res.ok = (res.core >= 0 && res.cnfg >= 0 && res.obsv >= 0 &&
            res.core != res.cnfg && res.core != res.obsv && res.cnfg != res.obsv);
  return res;
}

struct DtRangeMap {
  uint64_t childBase = 0;
  uint64_t parentBase = 0;
  uint64_t length = 0;
};

enum class BusMapKind : uint8_t {
  Missing = 0,     // no `ranges` property on non-root bus: fail-closed (skip)
  Identity = 1,    // empty `ranges` property or root bus: 1:1 translation
  Table = 2,       // non-empty `ranges` mapping table
  Invalid = 3,     // malformed/truncated/overflowing `ranges`: fail-closed
};

inline BusMapKind parseBigEndianBusRanges(const uint8_t *bytes, size_t byteLen,
                                          uint32_t childAddrCells, uint32_t parentAddrCells,
                                          uint32_t sizeCells,
                                          DtRangeMap *out, size_t maxOut, size_t *outCount)
{
  if (outCount) *outCount = 0u;
  if (byteLen == 0u) return BusMapKind::Identity;
  if (!bytes || !out || maxOut == 0u) return BusMapKind::Invalid;
  if ((childAddrCells != 1u && childAddrCells != 2u) ||
      (parentAddrCells != 1u && parentAddrCells != 2u) ||
      (sizeCells != 1u && sizeCells != 2u)) {
    return BusMapKind::Invalid;
  }
  const size_t tupleBytes = (size_t(childAddrCells) + size_t(parentAddrCells) + size_t(sizeCells)) * 4u;
  if (tupleBytes == 0u || (byteLen % tupleBytes) != 0u) return BusMapKind::Invalid;
  const size_t total = byteLen / tupleBytes;
  if (total > maxOut) return BusMapKind::Invalid;
  auto readU32BE = [bytes](size_t off) -> uint32_t {
    return (uint32_t(bytes[off]) << 24) |
           (uint32_t(bytes[off + 1u]) << 16) |
           (uint32_t(bytes[off + 2u]) << 8) |
           uint32_t(bytes[off + 3u]);
  };
  size_t count = 0u;
  for (size_t off = 0u; off < byteLen; off += tupleBytes) {
    uint64_t cBase = 0u;
    uint64_t pBase = 0u;
    uint64_t len = 0u;
    size_t pos = off;
    for (uint32_t i = 0u; i < childAddrCells; ++i, pos += 4u) {
      cBase = (cBase << 32) | uint64_t(readU32BE(pos));
    }
    for (uint32_t i = 0u; i < parentAddrCells; ++i, pos += 4u) {
      pBase = (pBase << 32) | uint64_t(readU32BE(pos));
    }
    for (uint32_t i = 0u; i < sizeCells; ++i, pos += 4u) {
      len = (len << 32) | uint64_t(readU32BE(pos));
    }
    if (len == 0u || !rangeFits64(cBase, len) || !rangeFits64(pBase, len)) {
      return BusMapKind::Invalid;
    }
    out[count++] = DtRangeMap{cBase, pBase, len};
  }
  if (outCount) *outCount = count;
  return BusMapKind::Table;
}

// Translate [addr, addr + size) through a single bus `ranges` mapping level.
inline bool translateBusRangeOnce(uint64_t addr, uint64_t size,
                                  BusMapKind kind, const DtRangeMap *maps, size_t mapCount,
                                  uint64_t *outAddr)
{
  if (!outAddr || size == 0u || !rangeFits64(addr, size)) return false;
  if (kind == BusMapKind::Identity) {
    *outAddr = addr;
    return true;
  }
  if (kind != BusMapKind::Table || !maps) return false;
  for (size_t i = 0u; i < mapCount; ++i) {
    const DtRangeMap &m = maps[i];
    if (isRangeContained(addr, size, m.childBase, m.length)) {
      const uint64_t offset = addr - m.childBase;
      if (!rangeFits64(m.parentBase, offset)) return false;
      const uint64_t translated = m.parentBase + offset;
      if (!rangeFits64(translated, size)) return false;
      *outAddr = translated;
      return true;
    }
  }
  return false;
}

// Parse big-endian DT `reg` cell tuples into (base, size).
// Supports addrCells in {1, 2} and sizeCells in {1, 2}.
// Sets `*truncated = true` if the property contains more tuples than `maxOut`
// or malformed trailing bytes. Returns number of decoded pairs written.
inline size_t parseBigEndianRegCells(const uint8_t *bytes, size_t byteLen,
                                     uint32_t addrCells, uint32_t sizeCells,
                                     Range *out, size_t maxOut, const char *name,
                                     bool *truncated = nullptr)
{
  if (truncated) *truncated = false;
  if (!bytes || !out || maxOut == 0u) {
    if (truncated && byteLen > 0u) *truncated = true;
    return 0u;
  }
  if ((addrCells != 1u && addrCells != 2u) || (sizeCells != 1u && sizeCells != 2u)) {
    if (truncated && byteLen > 0u) *truncated = true;
    return 0u;
  }
  const size_t tupleCells = size_t(addrCells) + size_t(sizeCells);
  const size_t tupleBytes = tupleCells * 4u;
  if (tupleBytes == 0u || byteLen < tupleBytes) {
    if (truncated && byteLen > 0u) *truncated = true;
    return 0u;
  }
  if (truncated && (byteLen % tupleBytes) != 0u) *truncated = true;
  auto readU32BE = [bytes](size_t off) -> uint32_t {
    return (uint32_t(bytes[off]) << 24) |
           (uint32_t(bytes[off + 1u]) << 16) |
           (uint32_t(bytes[off + 2u]) << 8) |
           uint32_t(bytes[off + 3u]);
  };
  size_t count = 0u;
  size_t off = 0u;
  for (; off + tupleBytes <= byteLen && count < maxOut; off += tupleBytes) {
    uint64_t base = 0u;
    uint64_t size = 0u;
    for (uint32_t i = 0u; i < addrCells; ++i) {
      base = (base << 32) | uint64_t(readU32BE(off + size_t(i) * 4u));
    }
    const size_t sizeOff = off + size_t(addrCells) * 4u;
    for (uint32_t i = 0u; i < sizeCells; ++i) {
      size = (size << 32) | uint64_t(readU32BE(sizeOff + size_t(i) * 4u));
    }
    if (size == 0u || !rangeFits64(base, size)) continue;
    Range r{};
    r.base = base;
    r.size = size;
    copyName(r.name, name);
    out[count++] = r;
  }
  if (truncated && off < byteLen) *truncated = true;
  return count;
}

class Policy {
 public:
  uint32_t gateSources = kGateNone;
  Range allow[kMaxAllowRanges] = {};
  uint32_t allowCount = 0;
  Range deny[kMaxDenyRanges] = {};
  uint32_t denyCount = 0;
  Range rpmh[kMaxRpmhRanges] = {};
  uint32_t rpmhCount = 0;
  Range spmi[kMaxSpmiWindows] = {};
  uint32_t spmiCount = 0;
  bool spmiReady = false;
  bool denyIncomplete = false;

  void reset()
  {
    gateSources = kGateNone;
    allowCount = 0u;
    denyCount = 0u;
    rpmhCount = 0u;
    spmiCount = 0u;
    spmiReady = false;
    denyIncomplete = false;
  }

  bool isDenyReady() const
  {
    return !denyIncomplete && denyCount > 0u;
  }

  bool addDeny(uint64_t base, uint64_t size, uint32_t flags, const char *name)
  {
    if (size == 0u || !rangeFits64(base, size) || denyCount >= kMaxDenyRanges) {
      denyIncomplete = true;
      return false;
    }
    Range &r = deny[denyCount++];
    r.base = base;
    r.size = size;
    r.flags = flags;
    r.reserved = 0u;
    copyName(r.name, name);
    return true;
  }

  bool addAllow(uint64_t base, uint64_t size, uint32_t flags, const char *name)
  {
    if (size == 0u || !rangeFits64(base, size) || allowCount >= kMaxAllowRanges) return false;
    // Enforce strictly read-only for any audit node or range overlapping SM8635 RO windows.
    if (isReadOnlyAuditName(name) || overlapsStaticReadOnly(base, size)) {
      flags |= kFlagReadOnly;
    }
    Range &r = allow[allowCount++];
    r.base = base;
    r.size = size;
    r.flags = flags;
    r.reserved = 0u;
    copyName(r.name, name);
    return true;
  }

  // Register a static table of strictly read-only MMIO windows.
  // Deny table always takes precedence and must already be ready.
  uint32_t registerStaticAllowReadOnly(const StaticReadOnlyRange *ranges, size_t count)
  {
    if (!isDenyReady() || !ranges) return 0u;
    uint32_t added = 0u;
    for (size_t idx = 0u; idx < count; ++idx) {
      const auto &r = ranges[idx];
      if (overlapsDeny(r.base, r.size)) continue;
      bool exists = false;
      for (uint32_t i = 0u; i < allowCount; ++i) {
        if (allow[i].base == r.base && allow[i].size == r.size) {
          allow[i].flags |= kFlagReadOnly;
          exists = true;
          break;
        }
      }
      if (!exists && addAllow(r.base, r.size, kFlagReadOnly, r.name)) {
        ++added;
      }
    }
    return added;
  }

  // Register canonical SM8635 LLCC read-only telemetry windows even when ADT omits
  // cache-controller@25000000. Deny table always takes precedence.
  uint32_t registerReadOnlyLlccRanges()
  {
    return registerStaticAllowReadOnly(
        kSm8635LlccReadOnlyRanges,
        sizeof(kSm8635LlccReadOnlyRanges) / sizeof(kSm8635LlccReadOnlyRanges[0]));
  }

  // Register canonical SM8635 PM/s2idle, RPMh DRV-2, and DPU 10.x read-only audit windows.
  // Deny table always takes precedence and must already be ready.
  uint32_t registerReadOnlyAuditRanges()
  {
    if (!isDenyReady()) return 0u;
    uint32_t added = 0u;
    added += registerStaticAllowReadOnly(
        kSm8635PmReadOnlyRanges,
        sizeof(kSm8635PmReadOnlyRanges) / sizeof(kSm8635PmReadOnlyRanges[0]));
    added += registerStaticAllowReadOnly(
        kSm8635DpuReadOnlyRanges,
        sizeof(kSm8635DpuReadOnlyRanges) / sizeof(kSm8635DpuReadOnlyRanges[0]));
    added += registerStaticAllowReadOnly(
        kSm8635S2idleReadOnlyRanges,
        sizeof(kSm8635S2idleReadOnlyRanges) / sizeof(kSm8635S2idleReadOnlyRanges[0]));
    added += registerStaticAllowReadOnly(
        kSm8635UfsReadOnlyRanges,
        sizeof(kSm8635UfsReadOnlyRanges) / sizeof(kSm8635UfsReadOnlyRanges[0]));
    for (const auto &r : kSm8635RpmhReadOnlyRanges) {
      if (overlapsDeny(r.base, r.size)) continue;
      bool exists = false;
      for (uint32_t i = 0u; i < rpmhCount; ++i) {
        if (rpmh[i].base == r.base && rpmh[i].size == r.size) {
          rpmh[i].flags |= (kFlagRpmhTcs | kFlagReadOnly);
          exists = true;
          break;
        }
      }
      if (!exists && addRpmh(r.base, r.size, kFlagRpmhTcs | kFlagReadOnly, r.name)) {
        ++added;
      }
    }
    return added;
  }

  bool addRpmh(uint64_t base, uint64_t size, uint32_t flags, const char *name)
  {
    if (size == 0u || !rangeFits64(base, size) || rpmhCount >= kMaxRpmhRanges) return false;
    Range &r = rpmh[rpmhCount++];
    r.base = base;
    r.size = size;
    r.flags = flags | kFlagReadOnly;
    r.reserved = 0u;
    copyName(r.name, name);
    return true;
  }

  bool addSpmiWindow(uint64_t base, uint64_t size, uint32_t flags, const char *name)
  {
    if (size == 0u || !rangeFits64(base, size) || spmiCount >= kMaxSpmiWindows) return false;
    Range &r = spmi[spmiCount++];
    r.base = base;
    r.size = size;
    r.flags = flags | kFlagReadOnly;
    r.reserved = 0u;
    copyName(r.name, name);
    return true;
  }

  bool overlapsDeny(uint64_t addr, uint64_t size) const
  {
    for (uint32_t i = 0u; i < denyCount; ++i) {
      if (rangesOverlap(addr, size, deny[i].base, deny[i].size)) return true;
    }
    return false;
  }

  Status validateMmio(uint64_t addr, uint32_t width, bool isWrite, const Range **matched = nullptr) const
  {
    if (matched) *matched = nullptr;
    if (!isEnabled(gateSources)) return Status::Disabled;
    if (!isDenyReady()) return Status::DramExcluded;
    if (!isValidWidth(width)) return Status::BadWidth;
    if ((addr & uint64_t(width - 1u)) != 0u) return Status::Unaligned;
    if (!rangeFits64(addr, uint64_t(width))) return Status::Overflow;
    // Fail-closed: DRAM / system memory / reserved-memory exclusions ALWAYS win.
    if (overlapsDeny(addr, uint64_t(width))) return Status::DramExcluded;
    // Defense-in-depth: static SM8635 read-only audit windows (LLCC, PM, RPMh, DPU 10.x)
    // ALWAYS reject writes before allow-list lookup, even if an allow entry lacked kFlagReadOnly.
    if (isWrite && overlapsStaticReadOnly(addr, uint64_t(width))) return Status::ReadOnly;
    for (uint32_t i = 0u; i < allowCount; ++i) {
      if (isRangeContained(addr, uint64_t(width), allow[i].base, allow[i].size)) {
        if (isWrite && (allow[i].flags & kFlagReadOnly)) return Status::ReadOnly;
        if (matched) *matched = &allow[i];
        return Status::Ok;
      }
    }
    return Status::OutOfRange;
  }

  Status validateSpmiRead(uint32_t slaveId, uint32_t periph, uint32_t reg, uint32_t byteCount) const
  {
    if (!isEnabled(gateSources)) return Status::Disabled;
    if (!isDenyReady()) return Status::DramExcluded;
    if (!spmiReady || spmiCount == 0u) return Status::NotSupported;
    if (slaveId > kSpmiMaxSid || periph > kSpmiMaxPeriph) return Status::InvalidArg;
    if (byteCount == 0u || byteCount > kSpmiMaxBytes) return Status::InvalidArg;
    if (reg >= kSpmiRegSpace || byteCount > (kSpmiRegSpace - reg)) return Status::OutOfRange;
    // Verify none of the configured SPMI windows overlap excluded DRAM.
    for (uint32_t i = 0u; i < spmiCount; ++i) {
      if (overlapsDeny(spmi[i].base, spmi[i].size)) return Status::DramExcluded;
    }
    return Status::Ok;
  }

  Status validateRpmhRead(uint64_t addr, uint32_t width, bool isWrite, const Range **matched = nullptr) const
  {
    if (matched) *matched = nullptr;
    if (!isEnabled(gateSources)) return Status::Disabled;
    if (!isDenyReady()) return Status::DramExcluded;
    if (isWrite) return Status::ReadOnly;
    if (!isValidWidth(width)) return Status::BadWidth;
    if ((addr & uint64_t(width - 1u)) != 0u) return Status::Unaligned;
    if (!rangeFits64(addr, uint64_t(width))) return Status::Overflow;
    for (uint32_t i = 0u; i < rpmhCount; ++i) {
      const Range &r = rpmh[i];
      if (!isRangeContained(addr, uint64_t(width), r.base, r.size)) continue;
      // TCS register blocks are strictly 32-bit word accesses and must never overlap DRAM/reserved-memory.
      if (r.flags & kFlagRpmhTcs) {
        if (overlapsDeny(addr, uint64_t(width))) return Status::DramExcluded;
        if (width != 4u) return Status::BadWidth;
        if (matched) *matched = &r;
        return Status::Ok;
      }
      // AOP cmd-db is a dedicated read-only reserved-memory region explicitly declared in DT.
      // It is ONLY permitted through kSelRpmhRead (never via general MMIO R/W).
      if (r.flags & kFlagRpmhCmdDb) {
        if (matched) *matched = &r;
        return Status::Ok;
      }
      if (overlapsDeny(addr, uint64_t(width))) return Status::DramExcluded;
      if (matched) *matched = &r;
      return Status::Ok;
    }
    if (overlapsDeny(addr, uint64_t(width))) return Status::DramExcluded;
    return Status::OutOfRange;
  }

  bool getRange(uint32_t kind, uint32_t index, RangeOut *out) const
  {
    if (!out) return false;
    const Range *arr = nullptr;
    uint32_t count = 0u;
    switch (kind) {
      case kRangeAllowMmio: arr = allow; count = allowCount; break;
      case kRangeDenyDram: arr = deny; count = denyCount; break;
      case kRangeRpmh: arr = rpmh; count = rpmhCount; break;
      case kRangeSpmi: arr = spmi; count = spmiCount; break;
      default: return false;
    }
    if (index >= count) return false;
    out->kind = kind;
    out->flags = arr[index].flags;
    out->base = arr[index].base;
    out->size = arr[index].size;
    copyName(out->name, arr[index].name);
    return true;
  }
};

inline int formatAuditLog(const AuditEntry &entry, char *out, size_t outSize)
{
  if (!out || outSize == 0u) return 0;
  return snprintf(
      out, outSize,
      "AUDIT op=%s pid=%u uid=%u addr=0x%016llx width=%u value=0x%016llx status=%s(%d)",
      entry.op ? entry.op : "unknown",
      entry.pid,
      entry.uid,
      static_cast<unsigned long long>(entry.addr),
      entry.width,
      static_cast<unsigned long long>(entry.value),
      statusName(static_cast<Status>(entry.status)),
      entry.status);
}

}  // namespace muyu::devproxy

#endif  // MUYU_DEVPROXY_POLICY_H
