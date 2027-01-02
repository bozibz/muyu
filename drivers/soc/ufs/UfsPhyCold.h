// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8635 ("cliffs") QMP v4 UFS PHY boot capture-and-replay cold path.
//
// Architecture (identical clean-room model to PianoDpu DpuCold.h):
//   - ZERO GPL code and ZERO copied PHY initialization register tables.
//   - Derived ONLY from muyu live/stock FDT facts:
//       * ufsphy_mem@1d80000: reg = <0x1d80000 0x2000>, compatible = "qcom,ufs-phy-qmp-v4-cliffs",
//         lanes-per-direction = <2>, resets = <&ufshc_mem 0> (REG_UFS_CFG1 0xdc bit 1),
//         vdd-phy-gdsc-supply = gcc_ufs_mem_phy_gdsc (0x19e000), qref_clk = tcsr_ufs_clkref_en (0x01ff1110).
//       * ufshc@1d84000: reg = <0x1d84000 0x3000 ...>, vdd-hba-supply = gcc_ufs_phy_gdsc (0x177004).
//   - At boot (BEFORE any GDSC collapse), capture already-initialized calibration registers from
//     ufsphy_mem@1d80000 while PCS_READY_STATUS is live, excluding RO/status/self-clearing/trigger
//     and PCS handshake registers.
//   - On cold wake (AFTER dual GDSCs, tcsr_ufs_clkref_en, GCC branch clocks, HCE=1, and UFSHC vendor
//     restore, and BEFORE UniPro pre-link attributes / DME_LINKSTARTUP), replay the captured snapshot
//     using the standard QMP handshake:
//       [optional REG_UFS_CFG1 UFS_PHY_SOFT_RESET] ->
//       SW_RESET=1 -> POWER_DOWN_CONTROL=1 -> replay (SerDes -> TX0 -> RX0 -> TX1 -> RX1 -> PCS) ->
//       SW_RESET=0 -> START_CONTROL -> bounded poll PCS_READY_STATUS.
//
// Fail-closed compile-time gate:
//   SM8635 ("cliffs") QMP v6 UFS PHY geometry, PCS handshake offsets, and RO/status exclusions were
//   empirically verified on live silicon via MuyuDevProxy winZ37b (full 8 KiB read-only dump,
//   2,048/2,048 words, 751 non-zero, 0 hangs, plus 2 full-window volatile diff sweeps).
//   Flipping kCliffsPhyLayoutVerified back to false fails capture()/reinit()/canCollapseGdsc() closed
//   with zero MMIO writes while keeping probeReadOnly() strictly read-only.
#ifndef NATIVE_UFS_PHY_COLD_H
#define NATIVE_UFS_PHY_COLD_H

#include <stdint.h>
#include <string.h>
#include "Muyu.h"

namespace ufs_phy_cold {

// Verified via live SM8635 readback (winZ37b MuyuDevProxy 0x1d80000..0x1d82000 + 2 diff sweeps).
constexpr bool kCliffsPhyLayoutVerified = true;

constexpr uint32_t kPhyWindowBytes = static_cast<uint32_t> (UFS_PHY_SIZE);  // 0x2000
constexpr uint32_t kMaxSnapshotRegs = kPhyWindowBytes / 4U;                 // 2048 words
constexpr uint32_t kBucketBytes = 0x100U;                                   // 256-byte discovery buckets
constexpr uint32_t kBucketCount = kPhyWindowBytes / kBucketBytes;           // 32 buckets
constexpr uint32_t kUnsetOff = 0xffffffffU;
constexpr uint32_t kFnvOffset = 2166136261U;
constexpr uint32_t kFnvPrime = 16777619U;

enum class BlockId : uint8_t {
  SerDes = 0,
  Tx0 = 1,
  Rx0 = 2,
  Tx1 = 3,
  Rx1 = 4,
  Pcs = 5,
  Count = 6,
};

constexpr unsigned kBlockCount = static_cast<unsigned> (BlockId::Count);

inline const char *blockName (BlockId id)
{
  switch (id) {
    case BlockId::SerDes: return "serdes";
    case BlockId::Tx0:    return "tx0";
    case BlockId::Rx0:    return "rx0";
    case BlockId::Tx1:    return "tx1";
    case BlockId::Rx1:    return "rx1";
    case BlockId::Pcs:    return "pcs";
    default:              return "?";
  }
}

struct BlockRange {
  BlockId id = BlockId::SerDes;
  const char *name = "";
  uint32_t offset = 0;   // byte offset relative to UFS_PHY_BASE (0x1d80000)
  uint32_t size = 0;     // byte length, multiple of 4 (0 = unconfigured)
};

struct PhyLayout {
  bool allowUnverified = false;   // host unit tests ONLY; live kernel keeps false
  bool layoutVerified = kCliffsPhyLayoutVerified;
  uint32_t windowSize = kPhyWindowBytes;
  uint32_t lanes = 2U;

  // PCS handshake offsets relative to UFS_PHY_BASE (0x1d80000).
  uint32_t pcsSwResetOff = kUnsetOff;
  uint32_t pcsPowerDownOff = kUnsetOff;
  uint32_t pcsStartOff = kUnsetOff;
  uint32_t pcsReadyStatusOff = kUnsetOff;

  // Handshake values and bounded timing parameters.
  uint32_t swResetAssertVal = 1U;
  uint32_t swResetDeassertVal = 0U;
  uint32_t powerDownUpVal = 1U;
  uint32_t startVal = 1U;
  uint32_t readyMask = 1U;
  uint32_t readyExpect = 1U;
  uint32_t readyTimeoutUs = 10000U;
  uint32_t readyPollStepUs = 10U;
  uint32_t postResetDelayUs = 10U;
  uint32_t postPowerUpDelayUs = 10U;

  // Optional UFSHC REG_UFS_CFG1 (0xdc) UFS_PHY_SOFT_RESET (bit 1); DT resets = <&ufshc_mem 0>.
  bool useHcPhySoftReset = false;
  uint32_t hcCfg1Off = UFS_HC_REG_CFG1;
  uint32_t hcPhySoftResetMask = UFS_HC_CFG1_PHY_SOFT_RESET;

  // Deterministic replay order: SerDes -> TX0 -> RX0 -> TX1 -> RX1 -> PCS.
  BlockRange blocks[kBlockCount] = {
    { BlockId::SerDes, "serdes", 0U, 0U },
    { BlockId::Tx0,    "tx0",    0U, 0U },
    { BlockId::Rx0,    "rx0",    0U, 0U },
    { BlockId::Tx1,    "tx1",    0U, 0U },
    { BlockId::Rx1,    "rx1",    0U, 0U },
    { BlockId::Pcs,    "pcs",    0U, 0U },
  };

  // Optional explicit whitelist of writable calibration offsets (nullptr = capture full block ranges).
  const uint32_t *whitelistOffs = nullptr;
  unsigned whitelistCount = 0;

  // Explicit RO / status / self-clearing / reset / trigger offsets excluded from capture and replay.
  // The 4 PCS handshake offsets above are ALWAYS excluded automatically.
  const uint32_t *excludeOffs = nullptr;
  unsigned excludeCount = 0;

  bool skipZeroOnCapture = false;
  unsigned minNonZero = 1U;
};

// PCS RO/status/debug registers excluded from capture and replay (in addition to the 4 PCS handshake
// offsets, which are always auto-excluded). Live-verified via winZ37b MuyuDevProxy dump:
//   - 0x0580: v4 ready status offset (live 0x03)
//   - 0x05cc, 0x05d8, 0x05e0..0x05fc: PCS tail status/debug words
constexpr uint32_t kCliffsExcludeOffs[] = {
  0x0580U,
  0x05ccU, 0x05d8U,
  0x05e0U, 0x05e4U, 0x05e8U, 0x05ecU,
  0x05f0U, 0x05f4U, 0x05f8U, 0x05fcU,
};

// Live-verified SM8635 ("cliffs") QMP v6 UFS PHY layout (winZ37b MuyuDevProxy 2,048/2,048 dump
// across 0x01d80000..0x01d82000, 751 non-zero words, 0 hangs, 2 full-window diff sweeps):
//   - SerDes: 0x0000 size 0x01d0 (excludes 0x01d0..0x01ff where 0x01e4 changed 0x7e->0x7f)
//   - PCS:    0x0400 size 0x0600 (0x0400..0x05fc core + 0x0600..0x07fc + 0x0800..0x09f0 tables)
//   - TX0:    0x1000 size 0x0400 (0x1008..0x13d4)
//   - RX0:    0x1400 size 0x0130 (excludes 0x1530..0x15ff live RX adaptation/telemetry regs)
//   - TX1:    0x1800 size 0x0400 (0x1808..0x1bd4, +0x800 stride from TX0)
//   - RX1:    0x1c00 size 0x0130 (excludes 0x1d30..0x1dff live RX adaptation/telemetry regs)
//   - Empty zero gaps: 0x0200..0x03ff, 0x0a00..0x0fff, 0x1600..0x17ff, 0x1e00..0x1fff
//   - QMP v6 PCS handshake (PCS base 0x0400): START=0x0400 (live 1), POWER_DOWN=0x0404 (live 1),
//     SW_RESET=0x0408 (live 0), READY_STATUS=0x05a8 (isolated live 0x43, bit 0 = 1).
constexpr PhyLayout cliffsLayout ()
{
  PhyLayout l {};
  l.allowUnverified = false;
  l.layoutVerified = kCliffsPhyLayoutVerified;
  l.windowSize = kPhyWindowBytes;
  l.lanes = 2U;

  l.pcsStartOff = 0x0400U;
  l.pcsPowerDownOff = 0x0404U;
  l.pcsSwResetOff = 0x0408U;
  l.pcsReadyStatusOff = 0x05a8U;

  l.swResetAssertVal = 1U;
  l.swResetDeassertVal = 0U;
  l.powerDownUpVal = 1U;
  l.startVal = 1U;
  l.readyMask = 1U;
  l.readyExpect = 1U;

  // Live FDT resets = <&ufshc_mem 0> (REG_UFS_CFG1 0xdc bit 1).
  l.useHcPhySoftReset = true;
  l.hcCfg1Off = UFS_HC_REG_CFG1;
  l.hcPhySoftResetMask = UFS_HC_CFG1_PHY_SOFT_RESET;

  // Deterministic replay order: SerDes -> TX0 -> RX0 -> TX1 -> RX1 -> PCS.
  l.blocks[0] = { BlockId::SerDes, "serdes", 0x0000U, 0x01d0U };
  l.blocks[1] = { BlockId::Tx0,    "tx0",    0x1000U, 0x0400U };
  l.blocks[2] = { BlockId::Rx0,    "rx0",    0x1400U, 0x0130U };
  l.blocks[3] = { BlockId::Tx1,    "tx1",    0x1800U, 0x0400U };
  l.blocks[4] = { BlockId::Rx1,    "rx1",    0x1c00U, 0x0130U };
  l.blocks[5] = { BlockId::Pcs,    "pcs",    0x0400U, 0x0600U };

  l.excludeOffs = kCliffsExcludeOffs;
  l.excludeCount = static_cast<unsigned> (sizeof (kCliffsExcludeOffs) / sizeof (kCliffsExcludeOffs[0]));
  l.skipZeroOnCapture = true;
  return l;
}

constexpr bool layoutReadyForLive ()
{
  return kCliffsPhyLayoutVerified;
}

struct RegEntry {
  uint16_t off;
  uint8_t block;
  uint8_t reserved;
  uint32_t val;
};
static_assert (sizeof (RegEntry) == 8U, "RegEntry must be compact 8-byte record");

struct Snapshot {
  bool valid = false;
  uint32_t layoutHash = 0;
  uint32_t checksum = 0;
  uint32_t count = 0;
  uint32_t nonZeroCount = 0;
  uint32_t skippedExcluded = 0;
  uint32_t pcsReadyBoot = 0;
  uint32_t swResetBoot = 0;
  uint32_t powerDownBoot = 0;
  uint32_t startBoot = 0;
  uint32_t hcCfg1Boot = 0;
  RegEntry entries[kMaxSnapshotRegs] = {};
};
static_assert (__is_trivially_copyable (Snapshot) && __is_standard_layout (Snapshot),
               "Snapshot must stay trivially copyable and standard layout");

struct BucketSummary {
  uint16_t baseOff = 0;
  uint16_t nonZero = 0;
  uint16_t firstNonZero = 0;
  uint16_t lastNonZero = 0;
  uint32_t hash = kFnvOffset;
};

struct ProbeReport {
  uint32_t totalWords = 0;
  uint32_t nonZeroWords = 0;
  uint32_t firstNonZeroOff = kUnsetOff;
  uint32_t lastNonZeroOff = kUnsetOff;
  uint32_t fullHash = kFnvOffset;
  bool hasHcCfg1 = false;
  uint32_t hcCfg1 = 0;
  bool hasPcs = false;
  uint32_t swReset = 0;
  uint32_t powerDown = 0;
  uint32_t start = 0;
  uint32_t readyStatus = 0;
  BucketSummary buckets[kBucketCount] = {};
};
static_assert (__is_trivially_copyable (ProbeReport) && __is_standard_layout (ProbeReport),
               "ProbeReport must stay trivially copyable and standard layout");

struct Diag {
  bool ok = false;
  const char *step = "";
  const char *why = "";
  uint32_t lastOff = kUnsetOff;
  uint32_t lastVal = 0;
  uint32_t writes = 0;
  uint32_t replayed = 0;
  uint32_t elapsedUs = 0;
};
static_assert (__is_trivially_copyable (Diag) && __is_standard_layout (Diag),
               "Diag must stay trivially copyable and standard layout");

// In-place resets: avoid materializing >16 KiB Snapshot / ProbeReport / Diag temporaries on the
// 16 KiB XNU kernel stack when functions below are inlined.
inline void reset (Snapshot &s)
{
  memset (&s, 0, sizeof (s));
}

inline void reset (ProbeReport &r)
{
  memset (&r, 0, sizeof (r));
  r.firstNonZeroOff = kUnsetOff;
  r.lastNonZeroOff = kUnsetOff;
  r.fullHash = kFnvOffset;
  for (uint32_t b = 0; b < kBucketCount; ++b) {
    r.buckets[b].hash = kFnvOffset;
  }
}

inline void reset (Diag &d)
{
  memset (&d, 0, sizeof (d));
  d.step = "";
  d.why = "";
  d.lastOff = kUnsetOff;
}

struct Io {
  void *ctx = nullptr;
  bool hasPhy = false;
  bool hasHc = false;
  uint32_t (*phyRead) (void *, uint32_t) = nullptr;
  void (*phyWrite) (void *, uint32_t, uint32_t) = nullptr;
  uint32_t (*hcRead) (void *, uint32_t) = nullptr;
  void (*hcWrite) (void *, uint32_t, uint32_t) = nullptr;
  void (*delayUs) (void *, uint32_t) = nullptr;
};

inline uint32_t fnv1aU32 (uint32_t h, uint32_t w)
{
  for (unsigned i = 0; i < 4U; ++i) {
    h ^= (w >> (i * 8U)) & 0xffU;
    h *= kFnvPrime;
  }
  return h;
}

inline uint32_t computeLayoutHash (const PhyLayout &l)
{
  uint32_t h = kFnvOffset;
  h = fnv1aU32 (h, l.windowSize);
  h = fnv1aU32 (h, l.lanes);
  h = fnv1aU32 (h, l.pcsSwResetOff);
  h = fnv1aU32 (h, l.pcsPowerDownOff);
  h = fnv1aU32 (h, l.pcsStartOff);
  h = fnv1aU32 (h, l.pcsReadyStatusOff);
  h = fnv1aU32 (h, l.swResetAssertVal);
  h = fnv1aU32 (h, l.swResetDeassertVal);
  h = fnv1aU32 (h, l.powerDownUpVal);
  h = fnv1aU32 (h, l.startVal);
  h = fnv1aU32 (h, l.readyMask);
  h = fnv1aU32 (h, l.readyExpect);
  h = fnv1aU32 (h, l.minNonZero);
  h = fnv1aU32 (h, l.useHcPhySoftReset ? 1U : 0U);
  h = fnv1aU32 (h, l.hcCfg1Off);
  h = fnv1aU32 (h, l.hcPhySoftResetMask);
  for (unsigned i = 0; i < kBlockCount; ++i) {
    h = fnv1aU32 (h, static_cast<uint32_t> (l.blocks[i].id));
    h = fnv1aU32 (h, l.blocks[i].offset);
    h = fnv1aU32 (h, l.blocks[i].size);
  }
  h = fnv1aU32 (h, l.whitelistCount);
  if (l.whitelistOffs) {
    for (unsigned i = 0; i < l.whitelistCount; ++i) h = fnv1aU32 (h, l.whitelistOffs[i]);
  }
  h = fnv1aU32 (h, l.excludeCount);
  if (l.excludeOffs) {
    for (unsigned i = 0; i < l.excludeCount; ++i) h = fnv1aU32 (h, l.excludeOffs[i]);
  }
  return h;
}

inline uint32_t computeSnapshotChecksum (const Snapshot &s)
{
  uint32_t h = kFnvOffset;
  h = fnv1aU32 (h, s.layoutHash);
  h = fnv1aU32 (h, s.count);
  h = fnv1aU32 (h, s.nonZeroCount);
  h = fnv1aU32 (h, s.pcsReadyBoot);
  const uint32_t n = s.count <= kMaxSnapshotRegs ? s.count : kMaxSnapshotRegs;
  for (uint32_t i = 0; i < n; ++i) {
    h = fnv1aU32 (h, static_cast<uint32_t> (s.entries[i].off) | (static_cast<uint32_t> (s.entries[i].block) << 16U));
    h = fnv1aU32 (h, s.entries[i].val);
  }
  return h;
}

inline bool isHandshakeOffset (const PhyLayout &l, uint32_t off)
{
  return off == l.pcsSwResetOff || off == l.pcsPowerDownOff ||
         off == l.pcsStartOff || off == l.pcsReadyStatusOff;
}

inline bool isExcludedOffset (const PhyLayout &l, uint32_t off)
{
  if (isHandshakeOffset (l, off)) return true;
  if (l.excludeOffs) {
    for (unsigned i = 0; i < l.excludeCount; ++i) {
      if (l.excludeOffs[i] == off) return true;
    }
  }
  return false;
}

inline bool isWhitelistedOffset (const PhyLayout &l, uint32_t off)
{
  if (!l.whitelistOffs || l.whitelistCount == 0U) return true;
  for (unsigned i = 0; i < l.whitelistCount; ++i) {
    if (l.whitelistOffs[i] == off) return true;
  }
  return false;
}

inline bool isReady (const PhyLayout &l, uint32_t regVal)
{
  return l.readyMask != 0U && (regVal & l.readyMask) == l.readyExpect;
}

inline bool hasValidPcsOffsets (const PhyLayout &l)
{
  const uint32_t offs[4] = { l.pcsSwResetOff, l.pcsPowerDownOff, l.pcsStartOff, l.pcsReadyStatusOff };
  if (l.windowSize == 0U || l.windowSize > kPhyWindowBytes || (l.windowSize & 3U) != 0U) return false;
  for (unsigned i = 0; i < 4U; ++i) {
    if (offs[i] == kUnsetOff || (offs[i] & 3U) != 0U || offs[i] >= l.windowSize) return false;
    for (unsigned j = i + 1U; j < 4U; ++j) {
      if (offs[i] == offs[j]) return false;
    }
  }
  return true;
}

inline bool validateLayout (const PhyLayout &l, const char **why)
{
  auto fail = [&] (const char *msg) {
    if (why) *why = msg;
    return false;
  };
  if (!l.allowUnverified && !l.layoutVerified) {
    return fail ("SM8635 QMP v4 UFS PHY offsets not yet live-verified");
  }
  if (l.windowSize == 0U || l.windowSize > kPhyWindowBytes || (l.windowSize & 3U) != 0U) {
    return fail ("invalid UFS PHY window size");
  }
  if (!hasValidPcsOffsets (l)) {
    return fail ("invalid or unconfigured QMP PCS handshake offsets");
  }
  if (l.readyMask == 0U || (l.readyExpect & l.readyMask) != l.readyExpect) {
    return fail ("invalid PCS_READY_STATUS mask/expect");
  }
  if (l.readyTimeoutUs == 0U || l.readyPollStepUs == 0U) {
    return fail ("invalid PCS_READY_STATUS timeout/step");
  }
  if (l.useHcPhySoftReset &&
      (l.hcPhySoftResetMask == 0U || (l.hcCfg1Off & 3U) != 0U || l.hcCfg1Off >= UFS_HC_SIZE)) {
    return fail ("invalid UFSHC REG_UFS_CFG1 offset or UFS_PHY_SOFT_RESET mask");
  }
  if (l.whitelistCount > 0U && !l.whitelistOffs) {
    return fail ("whitelist count non-zero with null pointer");
  }
  if (l.excludeCount > 0U && !l.excludeOffs) {
    return fail ("exclude count non-zero with null pointer");
  }
  if (l.excludeOffs) {
    for (unsigned i = 0; i < l.excludeCount; ++i) {
      if ((l.excludeOffs[i] & 3U) != 0U || l.excludeOffs[i] >= l.windowSize) {
        return fail ("exclude offset misaligned or out of bounds");
      }
    }
  }
  if (l.whitelistOffs) {
    for (unsigned i = 0; i < l.whitelistCount; ++i) {
      if ((l.whitelistOffs[i] & 3U) != 0U || l.whitelistOffs[i] >= l.windowSize) {
        return fail ("whitelist offset misaligned or out of bounds");
      }
      for (unsigned j = i + 1U; j < l.whitelistCount; ++j) {
        if (l.whitelistOffs[i] == l.whitelistOffs[j]) {
          return fail ("duplicate offset in whitelist");
        }
      }
    }
  }
  bool hasSerDes = false, hasPcs = false;
  for (unsigned i = 0; i < kBlockCount; ++i) {
    const BlockRange &b = l.blocks[i];
    if (static_cast<unsigned> (b.id) != i) {
      return fail ("PHY block replay order must be SerDes->Tx0->Rx0->Tx1->Rx1->Pcs");
    }
    if (b.size == 0U) continue;
    if ((b.offset & 3U) != 0U || (b.size & 3U) != 0U) {
      return fail ("PHY block range not 4-byte aligned");
    }
    if (b.offset >= l.windowSize || b.size > l.windowSize - b.offset) {
      return fail ("PHY block range out of bounds");
    }
    if (b.id == BlockId::SerDes) hasSerDes = true;
    if (b.id == BlockId::Pcs) hasPcs = true;
    for (unsigned j = i + 1U; j < kBlockCount; ++j) {
      const BlockRange &c = l.blocks[j];
      if (c.size == 0U) continue;
      const uint32_t bEnd = b.offset + b.size;
      const uint32_t cEnd = c.offset + c.size;
      if (b.offset < cEnd && c.offset < bEnd) {
        return fail ("PHY block ranges overlap");
      }
    }
  }
  if (!hasSerDes || !hasPcs) {
    return fail ("PHY layout requires SerDes and PCS blocks");
  }
  return true;
}

inline bool validateSnapshot (const PhyLayout &l, const Snapshot &s, const char **why)
{
  auto fail = [&] (const char *msg) {
    if (why) *why = msg;
    return false;
  };
  if (!validateLayout (l, why)) return false;
  if (!s.valid) return fail ("UFS PHY snapshot missing or invalid");
  if (s.count == 0U || s.count > kMaxSnapshotRegs) return fail ("UFS PHY snapshot count out of range");
  if (s.nonZeroCount < l.minNonZero) return fail ("UFS PHY snapshot incomplete (too few non-zero regs)");
  if (s.layoutHash != computeLayoutHash (l)) return fail ("UFS PHY snapshot layout hash mismatch");
  if (s.checksum != computeSnapshotChecksum (s)) return fail ("UFS PHY snapshot checksum mismatch");
  if (!isReady (l, s.pcsReadyBoot)) return fail ("UFS PHY snapshot boot PCS_READY_STATUS was not ready");
  return true;
}

// Strict fail-closed gate for SM8635 native-ufs-gdsc-sleep=1: allow dual-GDSC + TCSR collapse
// ONLY when TCSR clkref is live at boot AND native-ufs-phy-cold=1 AND a valid snapshot exists.
inline bool canCollapseGdsc (bool requested, bool tcsrBootOk, bool phyColdEnabled,
                             const PhyLayout &l, const Snapshot &s, const char **why)
{
  auto fail = [&] (const char *msg) {
    if (why) *why = msg;
    return false;
  };
  if (!requested) return false;
  if (!tcsrBootOk) return fail ("tcsr_ufs_clkref_en boot raw bit0!=1");
  if (!phyColdEnabled) return fail ("native-ufs-phy-cold=1 required for dual-GDSC collapse");
  return validateSnapshot (l, s, why);
}

// Strictly read-only discovery scan across 0x1d80000..0x1d82000 (ZERO writes).
inline bool probeReadOnly (const Io &io, const PhyLayout &l, ProbeReport &out)
{
  reset (out);
  if (!io.hasPhy || !io.phyRead) return false;
  const uint32_t win = (l.windowSize > 0U && l.windowSize <= kPhyWindowBytes && (l.windowSize & 3U) == 0U)
                       ? l.windowSize : kPhyWindowBytes;
  for (uint32_t b = 0; b < kBucketCount; ++b) {
    out.buckets[b].baseOff = static_cast<uint16_t> (b * kBucketBytes);
  }
  for (uint32_t off = 0; off < win; off += 4U) {
    const uint32_t val = io.phyRead (io.ctx, off);
    ++out.totalWords;
    out.fullHash = fnv1aU32 (out.fullHash, off);
    out.fullHash = fnv1aU32 (out.fullHash, val);
    const uint32_t bi = off / kBucketBytes;
    if (bi < kBucketCount) {
      BucketSummary &bs = out.buckets[bi];
      bs.hash = fnv1aU32 (bs.hash, val);
      if (val != 0U) {
        if (bs.nonZero == 0U) bs.firstNonZero = static_cast<uint16_t> (off);
        bs.lastNonZero = static_cast<uint16_t> (off);
        ++bs.nonZero;
      }
    }
    if (val != 0U) {
      if (out.firstNonZeroOff == kUnsetOff) out.firstNonZeroOff = off;
      out.lastNonZeroOff = off;
      ++out.nonZeroWords;
    }
  }
  if (io.hasHc && io.hcRead && (l.hcCfg1Off & 3U) == 0U && l.hcCfg1Off < UFS_HC_SIZE) {
    out.hasHcCfg1 = true;
    out.hcCfg1 = io.hcRead (io.ctx, l.hcCfg1Off);
  }
  if (hasValidPcsOffsets (l)) {
    out.hasPcs = true;
    out.swReset = io.phyRead (io.ctx, l.pcsSwResetOff);
    out.powerDown = io.phyRead (io.ctx, l.pcsPowerDownOff);
    out.start = io.phyRead (io.ctx, l.pcsStartOff);
    out.readyStatus = io.phyRead (io.ctx, l.pcsReadyStatusOff);
  }
  return true;
}

// Boot-time capture phase (read-only): must run BEFORE first GDSC collapse while ABL's PHY is live.
inline bool capture (const Io &io, const PhyLayout &l, Snapshot &out, const char **why)
{
  reset (out);
  auto fail = [&] (const char *msg) {
    out.valid = false;
    if (why) *why = msg;
    return false;
  };
  if (!validateLayout (l, why)) return false;
  if (!io.hasPhy || !io.phyRead) return fail ("UFS PHY MMIO not mapped");
  const uint32_t readyVal = io.phyRead (io.ctx, l.pcsReadyStatusOff);
  if (!isReady (l, readyVal)) return fail ("UFS PHY PCS_READY_STATUS not live at boot");
  out.pcsReadyBoot = readyVal;
  out.swResetBoot = io.phyRead (io.ctx, l.pcsSwResetOff);
  out.powerDownBoot = io.phyRead (io.ctx, l.pcsPowerDownOff);
  out.startBoot = io.phyRead (io.ctx, l.pcsStartOff);
  if (io.hasHc && io.hcRead && (l.hcCfg1Off & 3U) == 0U && l.hcCfg1Off < UFS_HC_SIZE) {
    out.hcCfg1Boot = io.hcRead (io.ctx, l.hcCfg1Off);
  }
  out.layoutHash = computeLayoutHash (l);

  for (unsigned bi = 0; bi < kBlockCount; ++bi) {
    const BlockRange &b = l.blocks[bi];
    if (b.size == 0U) continue;
    const uint32_t end = b.offset + b.size;
    for (uint32_t off = b.offset; off < end; off += 4U) {
      if (!isWhitelistedOffset (l, off)) continue;
      if (isExcludedOffset (l, off)) {
        ++out.skippedExcluded;
        continue;
      }
      if (out.count >= kMaxSnapshotRegs) return fail ("UFS PHY snapshot capacity exceeded");
      const uint32_t val = io.phyRead (io.ctx, off);
      if (l.skipZeroOnCapture && val == 0U) continue;
      out.entries[out.count++] = { static_cast<uint16_t> (off), static_cast<uint8_t> (b.id), 0U, val };
      if (val != 0U) ++out.nonZeroCount;
    }
  }
  if (out.count == 0U) return fail ("UFS PHY snapshot empty");
  if (out.nonZeroCount < l.minNonZero) return fail ("UFS PHY snapshot incomplete (too few non-zero regs)");
  out.checksum = computeSnapshotChecksum (out);
  out.valid = true;
  return true;
}

// Cold wake replay phase (wired to NativeUfs gPhyReinitFn).
// Fail-closed: returns false with exact diag.step/lastOff/lastVal/elapsedUs/why on any error.
inline bool reinit (const Io &io, const PhyLayout &l, const Snapshot &s, bool enabled, Diag &diag, const char **why)
{
  reset (diag);
  auto fail = [&] (const char *step, uint32_t off, uint32_t val, const char *msg) {
    diag.ok = false;
    diag.step = step;
    diag.why = msg;
    diag.lastOff = off;
    diag.lastVal = val;
    if (why) *why = msg;
    return false;
  };
  if (!enabled) return fail ("gate", kUnsetOff, 0U, "native-ufs-phy-cold is disabled");
  if (!io.hasPhy || !io.phyRead || !io.phyWrite) return fail ("io", kUnsetOff, 0U, "UFS PHY MMIO not mapped");
  const char *valWhy = nullptr;
  if (!validateSnapshot (l, s, &valWhy)) return fail ("snapshot", kUnsetOff, 0U, valWhy ? valWhy : "invalid PHY snapshot");
  if (l.useHcPhySoftReset && (!io.hasHc || !io.hcRead || !io.hcWrite)) {
    return fail ("hc-reset-io", l.hcCfg1Off, 0U, "UFSHC MMIO unavailable for UFS_PHY_SOFT_RESET");
  }

  // Pre-validate every snapshot entry before asserting SW_RESET or writing a single register.
  int lastBlock = -1;
  for (uint32_t i = 0; i < s.count; ++i) {
    const RegEntry &e = s.entries[i];
    if (e.off >= l.windowSize || (e.off & 3U) != 0U) {
      return fail ("replay validation", e.off, e.val, "snapshot offset misaligned or out of bounds");
    }
    if (isExcludedOffset (l, e.off)) {
      return fail ("replay validation", e.off, e.val, "snapshot contains excluded/handshake register");
    }
    if (e.block >= kBlockCount || static_cast<int> (e.block) < lastBlock) {
      return fail ("replay validation", e.off, e.val, "snapshot replay order invalid");
    }
    lastBlock = static_cast<int> (e.block);
  }

  // Optional UFSHC REG_UFS_CFG1 UFS_PHY_SOFT_RESET pulse (resets = <&ufshc_mem 0>).
  // Complete assert/delay/deassert BEFORE writing QMP SW_RESET=1 so the HC-level reset cannot
  // drop or clear the QMP PCS SW_RESET register write.
  if (l.useHcPhySoftReset) {
    const uint32_t savedHcCfg1 = io.hcRead (io.ctx, l.hcCfg1Off);
    diag.step = "UFS_PHY_SOFT_RESET assert";
    diag.lastOff = l.hcCfg1Off;
    diag.lastVal = savedHcCfg1 | l.hcPhySoftResetMask;
    io.hcWrite (io.ctx, l.hcCfg1Off, savedHcCfg1 | l.hcPhySoftResetMask);
    ++diag.writes;
    if (l.postResetDelayUs && io.delayUs) io.delayUs (io.ctx, l.postResetDelayUs);

    diag.step = "UFS_PHY_SOFT_RESET deassert";
    diag.lastOff = l.hcCfg1Off;
    diag.lastVal = savedHcCfg1 & ~l.hcPhySoftResetMask;
    io.hcWrite (io.ctx, l.hcCfg1Off, savedHcCfg1 & ~l.hcPhySoftResetMask);
    ++diag.writes;
  }

  // 1. Assert QMP SW_RESET.
  diag.step = "SW_RESET assert";
  diag.lastOff = l.pcsSwResetOff;
  diag.lastVal = l.swResetAssertVal;
  io.phyWrite (io.ctx, l.pcsSwResetOff, l.swResetAssertVal);
  ++diag.writes;
  if (l.postResetDelayUs && io.delayUs) io.delayUs (io.ctx, l.postResetDelayUs);

  // 2. Power up QMP PHY (POWER_DOWN_CONTROL = 1).
  diag.step = "POWER_DOWN_CONTROL up";
  diag.lastOff = l.pcsPowerDownOff;
  diag.lastVal = l.powerDownUpVal;
  io.phyWrite (io.ctx, l.pcsPowerDownOff, l.powerDownUpVal);
  ++diag.writes;
  if (l.postPowerUpDelayUs && io.delayUs) io.delayUs (io.ctx, l.postPowerUpDelayUs);

  // 3. Replay captured calibration register snapshot (SerDes -> TX0 -> RX0 -> TX1 -> RX1 -> PCS).
  diag.step = "replay";
  for (uint32_t i = 0; i < s.count; ++i) {
    const RegEntry &e = s.entries[i];
    diag.lastOff = e.off;
    diag.lastVal = e.val;
    io.phyWrite (io.ctx, e.off, e.val);
    ++diag.writes;
    ++diag.replayed;
  }

  // 4. Deassert QMP SW_RESET.
  diag.step = "SW_RESET deassert";
  diag.lastOff = l.pcsSwResetOff;
  diag.lastVal = l.swResetDeassertVal;
  io.phyWrite (io.ctx, l.pcsSwResetOff, l.swResetDeassertVal);
  ++diag.writes;

  // 5. Start SERDES + PCS (START_CONTROL).
  diag.step = "START_CONTROL";
  diag.lastOff = l.pcsStartOff;
  diag.lastVal = l.startVal;
  io.phyWrite (io.ctx, l.pcsStartOff, l.startVal);
  ++diag.writes;

  // 6. Bounded poll for PCS_READY_STATUS (fail-closed on timeout).
  diag.step = "PCS_READY_STATUS poll";
  uint32_t elapsed = 0;
  for (;;) {
    const uint32_t status = io.phyRead (io.ctx, l.pcsReadyStatusOff);
    diag.lastOff = l.pcsReadyStatusOff;
    diag.lastVal = status;
    diag.elapsedUs = elapsed;
    if (isReady (l, status)) {
      diag.ok = true;
      diag.step = "ready";
      diag.why = "";
      return true;
    }
    if (elapsed >= l.readyTimeoutUs) {
      return fail ("PCS_READY_STATUS poll", l.pcsReadyStatusOff, status, "PCS_READY_STATUS timed out");
    }
    const uint32_t step = (l.readyTimeoutUs - elapsed < l.readyPollStepUs)
                          ? (l.readyTimeoutUs - elapsed) : l.readyPollStepUs;
    if (io.delayUs) io.delayUs (io.ctx, step);
    elapsed += step;
  }
}

}  // namespace ufs_phy_cold

#endif  // NATIVE_UFS_PHY_COLD_H
