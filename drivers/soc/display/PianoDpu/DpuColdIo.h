// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable SM8635 runtime adapter helpers for DpuCold.h (piano-dpu-panel=2):
//   - AOP cmd-db lookup for "ldob8" (pmxr2230_l8 vddio, VRM slave 4, 1900 mV) and "mmcx.lvl" (ARC slave 3).
//   - Shared DRV-2 MMCX coordination via Sm8750MmVotes (slot SM8750_MM_DISPLAY = 2) and XNU's
//     piano_rpmh_write_batch() (which owns the DRV-2 lock internally; never touches DRV-2 TCS directly).
//   - DISP_RSC DRV-0 (0x0af20000, tcs-offset 0x1c00, tcs-stride 0x150, RSC v3) read-only probe,
//     strict HDR_00c (num_tcs / ncpt) decoding, SLEEP/WAKE pinned-vote check, and safe handling:
//       * On SM8635 live hardware (HDR_00c = 0x80000002 -> num_tcs=2, ncpt=16; FDT ACTIVE_ONLY=0,
//         SLEEP=1, WAKE=1, CONTROL=0), DISP_RSC has NO AMC slots. NEVER trigger AMC on slot 0/1;
//         MMCX drop/restore executes solely through shared DRV-2 (piano_rpmh_write_batch).
//       * On AMC-capable RSC v3 configurations (num_tcs >= 4), AMC uses IRQ_ENABLE |= bit,
//         checks IRQ_STATUS & bit == 0 before trigger, polls fresh IRQ_STATUS & bit, and cleans up
//         in order: AMC_TRIGGER -> AMC_ENABLE -> CMD_ENABLE -> IRQ_CLEAR -> restore origIrqEn.
//
// Clean-room BSD-2-Clause-Patent. No raw SPMI writes. Fail-closed on any missing resource,
// non-v3 ID, invalid HDR_00c, pinned SLEEP/WAKE mmcx vote, active other-client MMCX vote,
// readback mismatch, or poll timeout.
#pragma once

#include <stdint.h>
#include <Sm8750MmVotes.h>
#include "DpuCold.h"

namespace pianodpu {
namespace coldio {

// ------------------------------------------------------------------------------- verified SM8635 constants
constexpr uint64_t kCmdDb = 0x81c60000ULL;
constexpr uint32_t kCmdDbBytes = 0x20000u;
constexpr unsigned kCmdDbSlaveVrm = 4u;
constexpr unsigned kCmdDbSlaveArc = SM8750_MM_SLAVE_ARC;

// pmxr2230_l8 (panel vddio, 1900 mV = 0x1cfde0 uV) in live-fdt.dts: qcom,resource-name = "ldob8".
constexpr const char *kVddioName = "ldob8";
constexpr uint32_t kVddioMillivolts = cold::kO81VddioMicrovolts / 1000u;
static_assert(kVddioMillivolts == 1900u, "CSOT O81 vddio must be 1900 mV");
constexpr uint32_t kVrmVoltageOff = 0u;
constexpr uint32_t kVrmEnableOff = 4u;
constexpr uint32_t kVrmModeOff = 8u;
constexpr uint32_t kVrmModeNpm = 7u;

// XNU piano_rpmh_write_batch state values (matches PIANO_RPMH_STATE_* / MuyuThermalGuard.h).
constexpr uint32_t kRpmhStateActive = 0u;
constexpr uint32_t kRpmhStateWake = 1u;
constexpr uint32_t kRpmhStateSleep = 2u;

// Shared DRV-2 MMCX vote slot and display active floor (NOM_L1 = 0x140).
constexpr const char *kMmcxName = "mmcx.lvl";
constexpr uint32_t kMmcxDisplayVlvl = MUYU_O81_MMCX_VLVL;
constexpr uint32_t kDisplayTag = 0x44495350u;   // "DISP"
constexpr unsigned kDisplayClient = SM8750_MM_DISPLAY;
constexpr uint32_t kMmLockBoundMs = Sm8750MmDefaultBoundMs;

// DISP_RSC DRV-0 (0x0af20000, tcs-offset 0x1c00, tcs-stride 0x150, RSC v3.0.2 verified in winZ17).
// Live SM8635 HDR_00c = 0x80000002 -> num_tcs = 2, ncpt = 16 (FDT: ACTIVE_ONLY=0, SLEEP=1, WAKE=1, CONTROL=0).
constexpr uint32_t kDispRscMapBytes = 0x4000u;
constexpr uint32_t kDispRscId = 0x00u;
constexpr uint32_t kDispRscConfig = 0x0cu;
constexpr uint32_t kDispRscIrqEnable = cold::kDispRscTcsOffset + 0x00u;
constexpr uint32_t kDispRscIrqStatus = cold::kDispRscTcsOffset + 0x04u;
constexpr uint32_t kDispRscIrqClear = cold::kDispRscTcsOffset + 0x08u;
// RSC v3 TCS register offsets (relative to kDispRscTcsOffset + slot * kDispRscTcsStride).
constexpr uint32_t kDispRscTcsWait = 0x20u;
constexpr uint32_t kDispRscTcsCtrl = 0x24u;
constexpr uint32_t kDispRscTcsStatus = 0x28u;
constexpr uint32_t kDispRscTcsCmdEn = 0x2cu;
constexpr uint32_t kDispRscTcsMsgId = 0x34u;
constexpr uint32_t kDispRscTcsAddr = 0x38u;
constexpr uint32_t kDispRscTcsData = 0x3cu;
constexpr uint32_t kDispRscTcsCmdStride = 24u;
constexpr uint32_t kDispRscMaxAmcCount = 2u;
constexpr uint32_t kDispRscMaxTotalTcs = 4u;
constexpr uint32_t kDispRscMaxSnapCmds = 4u;
constexpr uint32_t kDispRscMsgIdWrite = 0x00010108u;
constexpr uint32_t kDispRscAmcEnable = 1u << 16;
constexpr uint32_t kDispRscAmcTrigger = 1u << 24;
constexpr unsigned kDispRscReadbackTries = 100u;
constexpr unsigned kDispRscCompletePolls = 100u;   // 100 * 1 ms = 100 ms max

static_assert(cold::kDispRscTcsOffset + kDispRscMaxTotalTcs * cold::kDispRscTcsStride <= kDispRscMapBytes,
              "DISP_RSC map window must cover up to 4 TCS slots");

constexpr uint32_t dispRscNumTcs(uint32_t hdrConfig) { return hdrConfig & 0x3fu; }
constexpr uint32_t dispRscNcpt(uint32_t hdrConfig) { return (hdrConfig >> 27) & 0x1fu; }

constexpr uint32_t dispRscTcsBase(unsigned slot)
{
  return cold::kDispRscTcsOffset + slot * cold::kDispRscTcsStride;
}

// ------------------------------------------------------------------------------- runtime state & snapshot
struct RpmhCmd {
  uint32_t addr = 0;
  uint32_t data = 0;
  uint32_t wait = 0;
};

struct DispRscTcsSnapshot {
  uint32_t ctrl = 0;
  uint32_t cmdEn = 0;
  uint32_t wait = 0;
  uint32_t status = 0;
  uint32_t cmdMsgId[kDispRscMaxSnapCmds] = {};
  uint32_t cmdAddr[kDispRscMaxSnapCmds] = {};
  uint32_t cmdData[kDispRscMaxSnapCmds] = {};
};

struct DispRscSnapshot {
  bool valid = false;
  uint32_t id = 0;
  uint32_t hdrConfig = 0;
  uint32_t numTcs = 0;
  uint32_t ncpt = 0;
  uint32_t amcCount = 0;    // 0 on SM8635 live DISP_RSC (SLEEP=1, WAKE=1 only)
  uint32_t sleepSlot = 0;
  uint32_t wakeSlot = 1;
  uint32_t irqEnable = 0;
  uint32_t irqStatus = 0;
  DispRscTcsSnapshot tcs[kDispRscMaxTotalTcs] = {};
};

struct Runtime {
  bool ready = false;
  bool mmcxRegistered = false;
  bool mmcxDropped = false;
  bool drv2SleepDropped = false;
  bool dispRscDropped = false;
  bool lastMmcxBusy = false;   // true when drop/wake hit MMCX contention or shared lock busy
  bool vddioOn = true;
  bool dispRscStuck[kDispRscMaxAmcCount] = {};

  uint32_t vddioAddr = 0;
  Sm8750MmArc mmcxArc = {};
  uint32_t mmcxNeedHlvl = 0;
  uint32_t savedMmcxHlvl = 0;
  uint32_t savedDisplayNeed = 0;
  uint32_t lastMmcxData = 0;

  DispRscSnapshot rscSnap = {};
  Sm8750MmVotes mmVotes = {};
  const char *lastError = "";
};

// ------------------------------------------------------------------------------- cmd-db MM0 BCM lookup & encoding
// Used by DpuSlices beforeScanout() if MuyuThermal still has stale gPanelDark != 0 during early
// wake (before NativeGopDisplay publishes piano-display-power=true) and clamps muyu-mm0-vote to
// COMMIT-only 0x40000000. Encodes the identical active BCM word as MuyuRpmhCmdDb::encodeBcmVoteBps.
struct Mm0Bcm {
  bool valid = false;
  uint32_t addr = 0;
  uint32_t unit = 0;
};

inline bool probeMm0Bcm(const uint8_t *db, uint32_t bytes, Mm0Bcm *out)
{
  if (!out) return false;
  *out = Mm0Bcm{};
  if (!db || bytes < 144u) return false;
  const auto le16 = [](const uint8_t *p) -> uint32_t {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8);
  };
  const auto le32 = [](const uint8_t *p) -> uint32_t {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
  };
  if (le32(db + 4u) != 0x0c0330dbu) return false;

  static constexpr uint8_t kKey[8] = {'M', 'M', '0', 0u, 0u, 0u, 0u, 0u};
  unsigned matches = 0u;
  uint32_t foundAddr = 0u, foundUnit = 0u;
  for (unsigned s = 0; s < 8u; ++s) {
    const uint8_t *h = db + 8u + 16u * s;
    const uint32_t slvId = le16(h + 0u);
    const uint32_t hdrOff = le16(h + 2u);
    const uint32_t dataOff = le16(h + 4u);
    const uint32_t cnt = le16(h + 6u);
    if (slvId != SM8750_MM_SLAVE_BCM || cnt == 0u) continue;
    const uint32_t entBase = 144u + hdrOff;
    const uint32_t dataBase = 144u + dataOff;
    if (entBase > bytes || cnt > (bytes - entBase) / 24u || dataBase > bytes) return false;
    for (uint32_t k = 0; k < cnt; ++k) {
      const uint8_t *e = db + entBase + 24u * k;
      bool same = true;
      for (unsigned i = 0; i < 8u && same; ++i) same = (e[i] == kKey[i]);
      if (!same) continue;
      const uint32_t addr = le32(e + 16u);
      const uint32_t auxLen = le16(e + 20u);
      const uint32_t auxOff = le16(e + 22u);
      if (!addr || (addr & 3u) != 0u || auxLen < 4u || auxOff > bytes - dataBase || auxLen > bytes - dataBase - auxOff)
        return false;
      const uint32_t unit = le32(db + dataBase + auxOff);
      if (!unit) return false;
      ++matches;
      foundAddr = addr;
      foundUnit = unit;
    }
  }
  if (matches != 1u) return false;
  out->valid = true;
  out->addr = foundAddr;
  out->unit = foundUnit;
  return true;
}

inline uint32_t encodeMm0BcmVoteBps(const Mm0Bcm &bcm, uint64_t avgBps, uint64_t peakBps)
{
  if (!bcm.valid || !bcm.addr || !bcm.unit) return 0u;
  constexpr uint32_t kCommit = 0x40000000u;
  constexpr uint32_t kValid = 0x20000000u;
  constexpr uint32_t kMax = 0x3fffu;
  if (avgBps == 0u && peakBps == 0u) return kCommit;
  const auto ceilClamp = [u = uint64_t(bcm.unit)](uint64_t bps) -> uint32_t {
    if (!bps) return 0u;
    const uint64_t q = bps / u;
    const uint64_t r = bps % u;
    const uint64_t v = q + (r != 0u ? 1u : 0u);
    return v > kMax ? kMax : uint32_t(v);
  };
  return kCommit | kValid | (ceilClamp(avgBps) << 14u) | ceilClamp(peakBps);
}

// ------------------------------------------------------------------------------- cmd-db validation
inline bool probeDisplayArc(const uint8_t *db, uint32_t bytes, Runtime *rt)
{
  if (!rt) return false;
  if (!db || bytes < 144u) {
    rt->lastError = "cmd-db unavailable";
    return false;
  }
  Sm8750MmArc mmcx = {};
  if (sm8750_mm_cmd_db_arc(db, bytes, kMmcxName, &mmcx) != 0 ||
      !mmcx.addr || (mmcx.addr & 3u) != 0u || mmcx.count < 2u) {
    rt->lastError = "cmd-db missing mmcx.lvl";
    return false;
  }
  uint32_t needHlvl = 0;
  if (sm8750_mm_arc_level(&mmcx, kMmcxDisplayVlvl, &needHlvl) != 0 || needHlvl == 0u) {
    rt->lastError = "cmd-db mmcx.lvl missing display corner";
    return false;
  }
  rt->mmcxArc = mmcx;
  rt->mmcxNeedHlvl = needHlvl;
  return true;
}

// ------------------------------------------------------------------------------- DISP_RSC DRV-0 helpers
template <class Backend>
bool rscWrChecked(Backend &b, uint32_t off, uint32_t value)
{
  if (!b.rscWr(off, value)) return false;
  for (unsigned i = 0; i < kDispRscReadbackTries; ++i) {
    if (b.rscRd(off) == value) return true;
    b.delayUs(1u);
  }
  return false;
}

template <class Backend>
bool snapshotDispRsc(Backend &b, const Runtime &rt, DispRscSnapshot *out, const char **why)
{
  if (!out) return false;
  DispRscSnapshot s;
  s.id = b.rscRd(kDispRscId);
  if (s.id == 0xffffffffu || ((s.id >> 16) & 0xffu) != 3u) {
    if (why) *why = "DISP_RSC DRV-0 not RSC v3";
    return false;
  }
  s.hdrConfig = b.rscRd(kDispRscConfig);
  if (s.hdrConfig == 0xffffffffu || s.hdrConfig == 0u) {
    if (why) *why = "DISP_RSC DRV-0 invalid config";
    return false;
  }
  s.numTcs = dispRscNumTcs(s.hdrConfig);
  s.ncpt = dispRscNcpt(s.hdrConfig);
  if (s.numTcs < 2u || s.numTcs > 16u || s.ncpt == 0u || s.ncpt > 16u) {
    if (why) *why = "DISP_RSC DRV-0 invalid num_tcs/ncpt";
    return false;
  }
  // SM8635 live DISP_RSC (HDR_00c=0x80000002 -> num_tcs=2, ncpt=16) has NO AMC slots:
  // FDT tcs-config is ACTIVE_ONLY=0, SLEEP=1, WAKE=1, CONTROL=0.
  if (s.numTcs >= 4u) {
    s.amcCount = kDispRscMaxAmcCount;
    s.sleepSlot = 2u;
    s.wakeSlot = 3u;
  } else {
    s.amcCount = 0u;
    s.sleepSlot = 0u;
    s.wakeSlot = 1u;
  }

  s.irqEnable = b.rscRd(kDispRscIrqEnable);
  s.irqStatus = b.rscRd(kDispRscIrqStatus);
  if (s.irqEnable == 0xffffffffu || s.irqStatus == 0xffffffffu) {
    if (why) *why = "DISP_RSC DRV-0 IRQ regs unreadable";
    return false;
  }

  const uint32_t slotCount = s.numTcs < kDispRscMaxTotalTcs ? s.numTcs : kDispRscMaxTotalTcs;
  const uint32_t validCmdMask = s.ncpt >= 32u ? 0xffffffffu : ((1u << s.ncpt) - 1u);
  bool anyAmcIdle = (s.amcCount == 0u);
  for (unsigned slot = 0; slot < slotCount; ++slot) {
    const uint32_t base = dispRscTcsBase(slot);
    DispRscTcsSnapshot &t = s.tcs[slot];
    t.wait = b.rscRd(base + kDispRscTcsWait);
    t.ctrl = b.rscRd(base + kDispRscTcsCtrl);
    t.status = b.rscRd(base + kDispRscTcsStatus);
    t.cmdEn = b.rscRd(base + kDispRscTcsCmdEn);
    if (t.wait == 0xffffffffu || t.ctrl == 0xffffffffu || t.status == 0xffffffffu || t.cmdEn == 0xffffffffu) {
      if (why) *why = "DISP_RSC DRV-0 TCS unreadable";
      return false;
    }
    if (slot < s.amcCount) {
      if (!rt.dispRscStuck[slot] && t.ctrl == 0u && t.cmdEn == 0u && t.wait == 0u && t.status == 1u &&
          (s.irqStatus & (1u << slot)) == 0u) {
        anyAmcIdle = true;
      }
    } else if (slot == s.sleepSlot || slot == s.wakeSlot) {
      if (t.cmdEn != 0u) {
        if (t.cmdEn & ~validCmdMask) {
          if (why) *why = "DISP_RSC SLEEP/WAKE TCS has unsupported cmd mask";
          return false;
        }
        // Scan all enabled slots up to ncpt; refuse if a non-zero mmcx.lvl vote is pinned there.
        for (unsigned i = 0; i < s.ncpt; ++i) {
          if (!(t.cmdEn & (1u << i))) continue;
          const uint32_t cmdOff = i * kDispRscTcsCmdStride;
          if (cmdOff + kDispRscTcsData >= cold::kDispRscTcsStride) {
            if (why) *why = "DISP_RSC SLEEP/WAKE TCS cmd out of bounds";
            return false;
          }
          const uint32_t c = base + cmdOff;
          const uint32_t msgId = b.rscRd(c + kDispRscTcsMsgId);
          const uint32_t addr = b.rscRd(c + kDispRscTcsAddr);
          const uint32_t data = b.rscRd(c + kDispRscTcsData);
          if (i < kDispRscMaxSnapCmds) {
            t.cmdMsgId[i] = msgId;
            t.cmdAddr[i] = addr;
            t.cmdData[i] = data;
          }
          if (addr == rt.mmcxArc.addr && data != 0u) {
            if (why) *why = "DISP_RSC SLEEP/WAKE TCS holds mmcx vote";
            return false;
          }
        }
      }
    }
  }
  if (!anyAmcIdle) {
    if (why) *why = "DISP_RSC DRV-0 no idle AMC TCS";
    return false;
  }
  s.valid = true;
  *out = s;
  return true;
}

// RSC v3 AMC transaction (only ever called when rt.rscSnap.amcCount > 0; never touches SLEEP/WAKE slots).
// Sequence: enable IRQ_ENABLE |= bit, verify IRQ_STATUS & bit == 0 before trigger, program MSGID/ADDR/DATA/
// CMD_ENABLE/AMC_ENABLE, trigger AMC_TRIGGER, poll fresh IRQ_STATUS & bit, then clean up in order:
// AMC_TRIGGER off -> AMC_ENABLE off -> CMD_ENABLE off -> IRQ_CLEAR -> restore origIrqEn.
template <class Backend>
bool dispRscSendAmc(Backend &b, Runtime &rt, uint32_t addr, uint32_t data)
{
  if (!rt.rscSnap.valid || rt.rscSnap.amcCount == 0u) {
    rt.lastError = "DISP_RSC has no AMC TCS";
    return false;
  }
  if (!addr || (addr & 3u) != 0u || data > 0xffu) {
    rt.lastError = "DISP_RSC invalid AMC command";
    return false;
  }
  const uint32_t irqStatus = b.rscRd(kDispRscIrqStatus);
  if (irqStatus == 0xffffffffu) {
    rt.lastError = "DISP_RSC IRQ_STATUS unreadable";
    return false;
  }
  const unsigned limit = rt.rscSnap.amcCount < kDispRscMaxAmcCount ? rt.rscSnap.amcCount : kDispRscMaxAmcCount;
  unsigned slot = limit;
  for (unsigned t = 0; t < limit; ++t) {
    if (rt.dispRscStuck[t]) continue;
    const uint32_t base = dispRscTcsBase(t);
    if (b.rscRd(base + kDispRscTcsCtrl) == 0u &&
        b.rscRd(base + kDispRscTcsCmdEn) == 0u &&
        b.rscRd(base + kDispRscTcsWait) == 0u &&
        (irqStatus & (1u << t)) == 0u &&
        b.rscRd(base + kDispRscTcsStatus) == 1u) {
      slot = t;
      break;
    }
  }
  if (slot == limit) {
    rt.lastError = "DISP_RSC no idle AMC TCS";
    return false;
  }
  const uint32_t base = dispRscTcsBase(slot);
  const uint32_t bit = 1u << slot;
  const uint32_t origIrqEn = b.rscRd(kDispRscIrqEnable);
  if (origIrqEn == 0xffffffffu) {
    rt.lastError = "DISP_RSC IRQ_ENABLE unreadable";
    return false;
  }

  // Confirm IRQ_STATUS bit is still clear immediately before arming and enable completion IRQ bit.
  if ((b.rscRd(kDispRscIrqStatus) & bit) != 0u) {
    rt.lastError = "DISP_RSC AMC IRQ already pending";
    return false;
  }
  bool ok = rscWrChecked(b, kDispRscIrqEnable, origIrqEn | bit) &&
            rscWrChecked(b, base + kDispRscTcsMsgId, kDispRscMsgIdWrite) &&
            rscWrChecked(b, base + kDispRscTcsAddr, addr) &&
            rscWrChecked(b, base + kDispRscTcsData, data) &&
            rscWrChecked(b, base + kDispRscTcsCmdEn, 1u) &&
            rscWrChecked(b, base + kDispRscTcsCtrl, kDispRscAmcEnable);
  if (!ok) {
    (void)rscWrChecked(b, base + kDispRscTcsCtrl, 0u);
    (void)rscWrChecked(b, base + kDispRscTcsCmdEn, 0u);
    const uint32_t curIrq = b.rscRd(kDispRscIrqEnable);
    if (curIrq != 0xffffffffu) (void)rscWrChecked(b, kDispRscIrqEnable, (curIrq & ~bit) | (origIrqEn & bit));
    rt.lastError = "DISP_RSC AMC readback mismatch";
    return false;
  }

  if (!b.rscWr(base + kDispRscTcsCtrl, kDispRscAmcEnable | kDispRscAmcTrigger)) {
    (void)rscWrChecked(b, base + kDispRscTcsCtrl, 0u);
    (void)rscWrChecked(b, base + kDispRscTcsCmdEn, 0u);
    (void)rscWrChecked(b, kDispRscIrqEnable, (b.rscRd(kDispRscIrqEnable) & ~bit) | (origIrqEn & bit));
    rt.lastError = "DISP_RSC AMC trigger write failed";
    return false;
  }

  // Poll fresh IRQ_STATUS & bit (and IDLE status) instead of stale CMD_STATUS words.
  bool done = false;
  for (unsigned p = 0; p < kDispRscCompletePolls; ++p) {
    const uint32_t curIrqSt = b.rscRd(kDispRscIrqStatus);
    if (curIrqSt != 0xffffffffu && (curIrqSt & bit) != 0u && b.rscRd(base + kDispRscTcsStatus) == 1u) {
      done = true;
      break;
    }
    b.sleepMs(1u);
  }
  if (!done) {
    // Leave TCS triggered as evidence with IRQ bit masked; never reuse this slot.
    const uint32_t curIrq = b.rscRd(kDispRscIrqEnable);
    if (curIrq != 0xffffffffu) (void)b.rscWr(kDispRscIrqEnable, curIrq & ~bit);
    rt.dispRscStuck[slot] = true;
    rt.lastError = "DISP_RSC AMC completion timeout";
    return false;
  }

  // Cleanup order: AMC_TRIGGER off -> AMC_ENABLE off -> CMD_ENABLE off -> IRQ_CLEAR -> restore origIrqEn.
  const bool clean = rscWrChecked(b, base + kDispRscTcsCtrl, kDispRscAmcEnable) &&
                     rscWrChecked(b, base + kDispRscTcsCtrl, 0u) &&
                     rscWrChecked(b, base + kDispRscTcsCmdEn, 0u);
  (void)b.rscWr(kDispRscIrqClear, bit);
  const uint32_t nowIrq = b.rscRd(kDispRscIrqEnable);
  const bool irqOk = nowIrq != 0xffffffffu &&
                     rscWrChecked(b, kDispRscIrqEnable, (nowIrq & ~bit) | (origIrqEn & bit));
  if (!clean || !irqOk) {
    rt.dispRscStuck[slot] = true;
    rt.lastError = "DISP_RSC AMC cleanup failed";
    return false;
  }
  return true;
}

// ------------------------------------------------------------------------------- Sm8750MmVotes glue
template <class Backend>
struct MmVoteCtx {
  Backend *b;
  Runtime *rt;
  static uint32_t address(void *c, unsigned r)
  {
    const Runtime *rt = static_cast<MmVoteCtx *>(c)->rt;
    return r == SM8750_MM_MMCX ? rt->mmcxArc.addr : 0u;
  }
  static int arcLevel(void *c, unsigned r, uint32_t vlvl, uint32_t *hlvl)
  {
    const Runtime *rt = static_cast<MmVoteCtx *>(c)->rt;
    return r == SM8750_MM_MMCX ? sm8750_mm_arc_level(&rt->mmcxArc, vlvl, hlvl) : -3;
  }
  static int send(void *c, const Sm8750MmCmd *cmds, unsigned count)
  {
    if (!cmds || !count || count > SM8750_MM_RESOURCES) return -2;
    RpmhCmd out[SM8750_MM_RESOURCES];
    for (unsigned i = 0; i < count; ++i) out[i] = {cmds[i].addr, cmds[i].data, 1u};
    return static_cast<MmVoteCtx *>(c)->b->rpmhWriteBatch(kRpmhStateActive, out, count) == 0 ? 0 : -5;
  }
  static void sleepMs(void *c, uint32_t ms) { static_cast<MmVoteCtx *>(c)->b->sleepMs(ms); }
};

// ------------------------------------------------------------------------------- init / contention / vddio / mmcxVote
// Register the active scanout independently of VDDIO, DISP_RSC and sleep
// depth. None of their failure paths may revoke the display client's need.
template <class Backend>
bool registerScanout(Runtime &rt, Backend &b, const uint8_t *cmdDb, uint32_t cmdDbBytes)
{
  rt = Runtime{};
  if (!probeDisplayArc(cmdDb, cmdDbBytes, &rt)) return false;

  volatile uint32_t *words = b.mmWords();
  volatile uint32_t *lock = b.mmLock();
  if (!words || !lock) {
    rt.lastError = "shared MM vote words unavailable";
    return false;
  }
  rt.mmVotes.words = words;
  rt.mmVotes.lock = lock;
  rt.mmVotes.tag = kDisplayTag;
  rt.mmVotes.client = kDisplayClient;
  rt.mmVotes.bound_ms = kMmLockBoundMs;
  rt.mmVotes.floor[SM8750_MM_MMCX] = 0u;   // never pin monotonic floor word (matches PianoVideo)

  MmVoteCtx<Backend> ctx{&b, &rt};
  const Sm8750MmVotesOps ops = {&ctx, MmVoteCtx<Backend>::address, MmVoteCtx<Backend>::arcLevel,
                                MmVoteCtx<Backend>::send, MmVoteCtx<Backend>::sleepMs, nullptr};
  rt.mmVotes.ops = &ops;
  const uint32_t need[SM8750_MM_RESOURCES] = {0u, kMmcxDisplayVlvl, 0u};
  const int rc = sm8750_mm_votes_update(&rt.mmVotes, 1u << SM8750_MM_MMCX, need);
  rt.mmVotes.ops = nullptr;
  if (rc != Sm8750MmOk) {
    rt.lastError = rc == Sm8750MmBusy ? "shared MM vote lock busy" : "DRV-2 mmcx.lvl init vote failed";
    return false;
  }

  rt.mmcxRegistered = true;
  rt.savedMmcxHlvl = rt.mmVotes.level[SM8750_MM_MMCX] ? rt.mmVotes.level[SM8750_MM_MMCX] : rt.mmcxNeedHlvl;
  rt.savedDisplayNeed = kMmcxDisplayVlvl;
  rt.lastMmcxData = rt.savedMmcxHlvl;
  return true;
}

inline bool probeVddio(Runtime &rt, const uint8_t *db, uint32_t bytes)
{
  uint32_t vddio = 0;
  if (sm8750_mm_cmd_db(db, bytes, kVddioName, kCmdDbSlaveVrm, &vddio, nullptr, nullptr) != 0 ||
      !vddio || (vddio & 3u) != 0u || (vddio >> 16) != kCmdDbSlaveVrm) {
    rt.lastError = "cmd-db missing ldob8";
    return false;
  }
  if (vddio == rt.mmcxArc.addr) {
    rt.lastError = "cmd-db address collision";
    return false;
  }
  rt.vddioAddr = vddio;
  return true;
}

template <class Backend>
bool init(Runtime &rt, Backend &b, const uint8_t *db, uint32_t bytes,
          bool allowCold = true, bool (*mapCold)() = nullptr)
{
  if (!registerScanout(rt, b, db, bytes)) return false;
  if (!allowCold) return true;
  if (!probeVddio(rt, db, bytes)) return false;
  if (mapCold && !mapCold()) return false;
  const char *rscWhy = nullptr;
  if (!snapshotDispRsc(b, rt, &rt.rscSnap, &rscWhy)) {
    rt.lastError = rscWhy ? rscWhy : "DISP_RSC probe failed";
    return false;
  }
  rt.ready = true;
  rt.lastError = "";
  return true;
}

// Non-blocking pre-sleep check called BEFORE blanking the panel or tearing down DSI/PHY/GDSC.
// Returns nullptr when clear to enter Level 2 cold sleep, or a reason string (with *busy=true
// for transient contention so callers skip cleanly without screen glitch or degrading Level 2).
inline const char *mmcxContentionReason(Runtime &rt, bool *busy)
{
  if (busy) *busy = false;
  if (!rt.ready || !rt.mmcxRegistered || !rt.mmVotes.words || !rt.mmVotes.lock) {
    return "MMCX runtime not ready";
  }
  uint32_t expected = 0u;
  if (!__atomic_compare_exchange_n(rt.mmVotes.lock, &expected, kDisplayTag, 0, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
    if (busy) *busy = true;
    rt.lastMmcxBusy = true;
    rt.lastError = "shared MM vote lock busy";
    return rt.lastError;
  }
  const char *why = nullptr;
  const uint32_t valid = sm8750_mm_load(&rt.mmVotes.words[SM8750_MM_SENT_VALID]);
  if (!(valid & (1u << SM8750_MM_MMCX))) {
    why = "mmcx sent cache invalid";
  } else if (sm8750_mm_holders(&rt.mmVotes, SM8750_MM_MMCX) & ~(1u << kDisplayClient)) {
    if (busy) *busy = true;
    rt.lastMmcxBusy = true;
    why = "mmcx held by another client";
  }
  sm8750_mm_unlock(&rt.mmVotes);
  if (why) rt.lastError = why;
  return why;
}

// pmxr2230_l8 ("ldob8", 1900 mV) enable/disable via apps DRV-2 (piano_rpmh_write_batch).
template <class Backend>
bool vddioVote(Runtime &rt, Backend &b, bool on)
{
  if (!rt.ready || !rt.vddioAddr) {
    rt.lastError = "ldob8 not ready";
    return false;
  }
  RpmhCmd cmds[3];
  unsigned count = 0;
  if (on) {
    cmds[count++] = {rt.vddioAddr + kVrmVoltageOff, kVddioMillivolts, 1u};
    cmds[count++] = {rt.vddioAddr + kVrmModeOff, kVrmModeNpm, 1u};
    cmds[count++] = {rt.vddioAddr + kVrmEnableOff, 1u, 1u};
  } else {
    cmds[count++] = {rt.vddioAddr + kVrmEnableOff, 0u, 1u};
  }
  const int kr = b.rpmhWriteBatch(kRpmhStateActive, cmds, count);
  if (kr != 0) {
    rt.lastError = on ? (kr == 6 ? "ldob8 on busy" : "ldob8 on failed")
                      : (kr == 6 ? "ldob8 off busy" : "ldob8 off failed");
    return false;
  }
  rt.vddioOn = on;
  return true;
}

// Safe coordinated MMCX drop/restore across DRV-2 (Sm8750MmVotes) and optional DISP_RSC DRV-0 AMC TCS.
//   * On SM8635 live DISP_RSC (HDR_00c=0x80000002 -> amcCount=0), never touches DISP_RSC AMC; drops/restores
//     solely via DRV-2 SLEEP/ACTIVE votes after verifying SLEEP/WAKE TCS has no pinned mmcx.lvl vote.
//   * On wake (on=true), computes restoreHlvl = max(savedMmcxHlvl, current max of need[MMCX][*], floor[MMCX],
//     sent[MMCX] when valid) so wake NEVER downgrades a concurrent VIDEO/CAMERA/GPU vote.
// Mode 2 gates DRV0. Only the two empty, AMC-less slots verified immediately
// before the hardware handshake may use a pre-collapse snapshot.
inline bool emptyMode2Slots(const DispRscSnapshot &s)
{
  if (!s.valid || s.id != 0x30200 || s.hdrConfig != 0x80000002 ||
      s.numTcs != 2 || s.amcCount != 0 || s.sleepSlot != 0 || s.wakeSlot != 1) return false;
  for (unsigned i = 0; i != 2; ++i)
    if (s.tcs[i].wait || s.tcs[i].cmdEn || s.tcs[i].ctrl) return false;
  return true;
}

template <class Backend>
bool mmcxVote(Runtime &rt, Backend &b, bool on, const DispRscSnapshot *parked = nullptr)
{
  // Preserve lastMmcxBusy across rollback/wake so callers can distinguish temporary
  // contention (VIDEO/CAMERA holding MMCX or lock busy) from a real hardware fault.
  if (!on) rt.lastMmcxBusy = false;
  if (!rt.ready || !rt.mmcxRegistered || !rt.mmcxArc.addr) {
    rt.lastError = "MMCX runtime not ready";
    return false;
  }

  MmVoteCtx<Backend> ctx{&b, &rt};
  const Sm8750MmVotesOps ops = {&ctx, MmVoteCtx<Backend>::address, MmVoteCtx<Backend>::arcLevel,
                                MmVoteCtx<Backend>::send, MmVoteCtx<Backend>::sleepMs, nullptr};
  rt.mmVotes.ops = &ops;
  const int lockRc = sm8750_mm_lock(&rt.mmVotes);
  if (lockRc != Sm8750MmOk) {
    rt.mmVotes.ops = nullptr;
    if (lockRc == Sm8750MmBusy) rt.lastMmcxBusy = true;
    rt.lastError = "shared MM vote lock busy";
    return false;
  }

  bool ok = true;
  if (!on) {
    if (rt.mmcxDropped) {
      sm8750_mm_unlock(&rt.mmVotes);
      rt.mmVotes.ops = nullptr;
      return true;
    }
    const uint32_t valid = sm8750_mm_load(&rt.mmVotes.words[SM8750_MM_SENT_VALID]);
    if (!(valid & (1u << SM8750_MM_MMCX))) {
      rt.lastError = "mmcx sent cache invalid";
      ok = false;
    } else if (sm8750_mm_holders(&rt.mmVotes, SM8750_MM_MMCX) & ~(1u << kDisplayClient)) {
      rt.lastMmcxBusy = true;
      rt.lastError = "mmcx held by another client";
      ok = false;
    } else {
      const char *rscWhy = nullptr;
      DispRscSnapshot fresh;
      const bool readOk = parked ? emptyMode2Slots(*parked) : snapshotDispRsc(b, rt, &fresh, &rscWhy);
      if (!readOk) {
        rt.lastError = rscWhy ? rscWhy : "DISP_RSC pre-drop snapshot failed";
        ok = false;
      } else {
        rt.rscSnap = parked ? *parked : fresh;
        rt.savedMmcxHlvl = sm8750_mm_load(&rt.mmVotes.words[sm8750_mm_sent_index(SM8750_MM_MMCX)]);
        rt.savedDisplayNeed = sm8750_mm_need(&rt.mmVotes, SM8750_MM_MMCX, kDisplayClient);
        if (!rt.savedMmcxHlvl) {
          rt.lastError = "mmcx held level is zero";
          ok = false;
        } else {
          // Step 1: Drop DRV-2 SLEEP vote (so s2idle can collapse MMCX while asleep).
          const RpmhCmd sleepZero = {rt.mmcxArc.addr, 0u, 0u};
          if (b.rpmhWriteBatch(kRpmhStateSleep, &sleepZero, 1u) != 0) {
            rt.lastError = "DRV-2 mmcx SLEEP drop failed";
            ok = false;
          } else {
            rt.drv2SleepDropped = true;
            // Step 2: Only when DISP_RSC actually has AMC slots (num_tcs >= 4), withdraw via AMC TCS.
            // On SM8635 (HDR_00c=0x80000002, amcCount=0), DRV-2 is the sole mmcx.lvl vote channel.
            if (rt.rscSnap.amcCount > 0u) {
              if (!dispRscSendAmc(b, rt, rt.mmcxArc.addr, 0u)) {
                const RpmhCmd sleepRestore = {rt.mmcxArc.addr, rt.savedMmcxHlvl, 1u};
                if (b.rpmhWriteBatch(kRpmhStateSleep, &sleepRestore, 1u) == 0) rt.drv2SleepDropped = false;
                ok = false;
              } else {
                rt.dispRscDropped = true;
                rt.mmcxDropped = true;
                rt.lastMmcxData = 0u;
              }
            } else {
              rt.dispRscDropped = false;
              rt.mmcxDropped = true;
              rt.lastMmcxData = 0u;
            }
          }
        }
      }
    }
  } else {
    // Wake path is idempotent and NEVER downgrades another client's concurrent MMCX vote.
    const uint32_t saved = rt.savedMmcxHlvl ? rt.savedMmcxHlvl : rt.mmcxNeedHlvl;
    uint32_t maxVlvl = rt.savedDisplayNeed ? rt.savedDisplayNeed : kMmcxDisplayVlvl;
    for (unsigned c = 0; c < SM8750_MM_CLIENTS; ++c) {
      const uint32_t n = sm8750_mm_need(&rt.mmVotes, SM8750_MM_MMCX, c);
      if (n > maxVlvl) maxVlvl = n;
    }
    const uint32_t floorVlvl = sm8750_mm_load(&rt.mmVotes.words[sm8750_mm_floor_index(SM8750_MM_MMCX)]);
    if (floorVlvl > maxVlvl) maxVlvl = floorVlvl;
    uint32_t currentMaxHlvl = 0u;
    if (sm8750_mm_arc_level(&rt.mmcxArc, maxVlvl, &currentMaxHlvl) != 0) {
      rt.lastError = "mmcx restore corner unavailable";
      ok = false;
    }
    uint32_t restoreHlvl = currentMaxHlvl > saved ? currentMaxHlvl : saved;
    const uint32_t valid = sm8750_mm_load(&rt.mmVotes.words[SM8750_MM_SENT_VALID]);
    if (valid & (1u << SM8750_MM_MMCX)) {
      const uint32_t sentHlvl = sm8750_mm_load(&rt.mmVotes.words[sm8750_mm_sent_index(SM8750_MM_MMCX)]);
      if (sentHlvl > restoreHlvl) restoreHlvl = sentHlvl;
    }

    if (ok && rt.dispRscDropped) {
      if (!dispRscSendAmc(b, rt, rt.mmcxArc.addr, restoreHlvl)) {
        ok = false;
      } else {
        rt.dispRscDropped = false;
      }
    }
    if (ok && (rt.drv2SleepDropped || rt.mmcxDropped)) {
      const RpmhCmd restoreCmd = {rt.mmcxArc.addr, restoreHlvl, 1u};
      if (b.rpmhWriteBatch(kRpmhStateActive, &restoreCmd, 1u) != 0 ||
          b.rpmhWriteBatch(kRpmhStateSleep, &restoreCmd, 1u) != 0) {
        rt.lastError = "DRV-2 mmcx restore failed";
        ok = false;
      } else {
        rt.drv2SleepDropped = false;
        rt.mmcxDropped = false;
        rt.lastMmcxData = restoreHlvl;
      }
    }
  }

  sm8750_mm_unlock(&rt.mmVotes);
  rt.mmVotes.ops = nullptr;
  return ok;
}

}  // namespace coldio
}  // namespace pianodpu
