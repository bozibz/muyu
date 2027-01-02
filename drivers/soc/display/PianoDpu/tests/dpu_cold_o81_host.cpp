// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for SM8635 (cliffs) + CSOT O81 DpuCold.h, DpuColdLink.h, and two-level piano-dpu-panel.

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "../DpuCold.h"
#include "../DpuColdLink.h"
#include "../DpuSliceArgs.h"

namespace {

int gFailures = 0;

void expect(bool cond, const char *msg, int line)
{
  if (!cond) {
    fprintf(stderr, "FAIL line %d: %s\n", line, msg);
    ++gFailures;
  }
}
#define CHECK(c) expect((c), #c, __LINE__)

using namespace pianodpu;
using namespace pianodpu::cold;

// Full-table ColdConfig using the REAL verified SM8635 dispcc-cliffs & CSOT O81 defaults (allowUnverified = false).
ColdConfig makeTestCfg()
{
  ColdConfig cfg{};
  return cfg;
}

struct MockIo {
  std::map<uint64_t, uint32_t> regs;
  std::vector<uint8_t> dcsLog;
  std::vector<uint32_t> dcsHdrLog;
  std::vector<std::pair<unsigned, bool>> pinLog;
  std::vector<bool> vddioLog;
  std::vector<bool> rscVoteLog;
  std::vector<uint64_t> pllLockReads;
  std::vector<uint64_t> refused;
  uint64_t us = 0;
  bool vddioState = true;
  bool linksDownAtReset = false;
  bool rscVoteState = true;
  bool forcePllNoLock = false;
  bool forceGdscDownTimeout = false;
  bool forceGdscUpTimeout = false;
  bool forceVbifHaltTimeout = false;
  uint32_t vbifHaltDelayUs = 0;        // simulate slow AXI drain (e.g. 10 ms > legacy 4 ms)
  bool vbifStuckUntilCtlReset = false; // require CTL_SW_RESET before VBIF AXI halt acks
  bool ctlSwResetSeen = false;
  uint32_t ctlSwResetCount = 0;
  uint64_t lastCtlSwResetWriteIdx = 0;
  uint64_t vbifHaltAssertUs = 0;
  uint32_t vbifHaltDeassertCount = 0;
  uint32_t ctlFlushDrainPolls = 0;     // non-zero: CTL0 FLUSH stays pending for N reads before draining
  bool forceCtlFlushStuck = false;     // keep CTL0 FLUSH non-zero after abort/rollback to verify latch check
  bool requireCtlStartToLatch = false; // require CTL_START=1 after CTL_SW_RESET before CTL_FLUSH clears
  uint32_t ctlRollbackLatchDelayUs = 0; // simulate slow post-rollback first-frame latch (e.g. 65 ms at 30 Hz VRR)
  uint64_t ctlFlushIntfStartUs = 0;
  uint64_t ctlDspp0FlushWriteIdx = 0;
  uint64_t ctlStartWriteIdx = 0;
  uint32_t ctlStartVal = 0;
  uint32_t intfEnRestartCount[2] = {};
  bool forceRscDropFail = false;
  bool forceVddioOffFail = false;
  bool forceLinkBranchOffFail = false;
  bool forceIntfNoStart = false;
  bool forceLaneNotLp11 = false;
  unsigned forceStallIntfMask = 0u;   // bit 0: INTF1 frame count stalled, bit 1: INTF2 stalled
  uint32_t frameAdvanceAfterUs = 0u;  // when non-zero, INTF1/2 frame counters hold steady until us >= this timestamp
  uint32_t mockFrame[2] = {100u, 100u};
  uint64_t intf1DisableUs = 0u;
  uint64_t lastCtlFlushWriteIdx = 0;
  uint64_t intfEnWriteIdx[2] = {};
  uint64_t pllStartWriteIdx = 0;
  uint64_t slaveOutdivWriteIdx = 0;
  uint64_t slaveClkCfg0WriteIdx = 0;
  uint64_t slaveClkCfg1WriteIdx = 0;
  uint64_t slavePerfOptWriteIdx = 0;
  uint64_t intfStopOrder[2] = {};
  uint64_t writeSeq = 0;
  int forceDcsFailCmd = -1;
  bool mdpBranchOffBeforePark = false;
  bool sawDpuWriteAfterGdscFail = false;
  bool corruptDpuOnWrite = false;
  uint64_t corruptDpuAddr = 0;
  uint32_t corruptDpuVal = 0xdeadbeefu;
  bool corruptPllOnRead = false;
  uint64_t corruptPllAddr = 0;
  uint32_t corruptPllVal = 0xbad00001u;
  bool wipeOnRscDrop = true;
  bool dsi01d4ReadOnly = false;
  uint32_t dsi01d4WriteCount[2] = {};
  ColdConfig cfg{};
  uint32_t lastDsiCmd[2] = {};
  uint32_t lastDsiHdr[2] = {};
  unsigned tpgWordIdx = 0;
  uint32_t pllLockPolls = 0;

  uint32_t rd(uint64_t pa)
  {
    if (corruptPllOnRead && pa == corruptPllAddr && rscVoteState) return corruptPllVal;
    for (unsigned l = 0; l < 2u; ++l) {
      if (pa == kDsi[l] + kDsiIntrCtrl) {
        if (forceDcsFailCmd >= 0 && int(lastDsiCmd[0]) == forceDcsFailCmd) return regs[pa] & ~panel::kIntDmaDone;
        return regs[pa] | panel::kIntDmaDone;
      }
      if (pa == kDsi[l] + kDsiLaneStatus) {
        if (forceLaneNotLp11 && l == 1u) return 0x07u;
        return regs[pa];
      }
      if (pa == kDsiPll[l] + kPllStatusOne) {
        return l == 0u ? (regs[pa] | 1u) : regs[pa];
      }
      if (pa == kDsiPhy[l] + kPhyStatus) {
        return regs[pa] | 1u;
      }
    }
    if (pa == kVbif + kVbifAxiHalt1) {
      if (forceVbifHaltTimeout) return 0u;
      if (vbifStuckUntilCtlReset && !ctlSwResetSeen) return 0u;
      if ((regs[kVbif + kVbifAxiHalt0] & 1u) == 0u) return 0u;
      if (vbifHaltDelayUs && (us - vbifHaltAssertUs) < vbifHaltDelayUs) return 0u;
      return 1u;
    }
    if (pa == slices::ctlReg(0u, kCtlFlush) && ctlFlushDrainPolls > 0u) {
      --ctlFlushDrainPolls;
      if (ctlFlushDrainPolls == 0u) regs[pa] = 0u;
      return ctlFlushDrainPolls > 0u ? (regs[pa] | 1u) : 0u;
    }
    if (pa == slices::ctlReg(0u, kCtlFlush) && ctlSwResetSeen && !forceCtlFlushStuck &&
        ((regs[slices::intfReg(1u, kIntfEn)] & 1u) || (regs[slices::intfReg(2u, kIntfEn)] & 1u))) {
      if (requireCtlStartToLatch && ctlStartWriteIdx <= lastCtlFlushWriteIdx) return regs[pa];
      if (ctlRollbackLatchDelayUs && (us - ctlFlushIntfStartUs) < ctlRollbackLatchDelayUs) return regs[pa];
      regs[pa] = 0u;
      return 0u;
    }
    if (pa == slices::ctlReg(0u, kCtlSwReset)) {
      return 0u;   // self-cleared CTL_SW_RESET
    }
    for (unsigned i = 1u; i <= 2u; ++i) {
      if (pa == slices::intfReg(i, kIntfStatus)) {
        if (forceIntfNoStart) return 0u;
        return (regs[slices::intfReg(i, kIntfEn)] & 1u) ? slices::kIntfStatusOn : 0u;
      }
      if (pa == slices::intfReg(i, kIntfFrameCount)) {
        if ((regs[slices::intfReg(i, kIntfEn)] & 1u) && !(forceStallIntfMask & (1u << (i - 1u)))) {
          if (frameAdvanceAfterUs && us < frameAdvanceAfterUs) return mockFrame[i - 1u];
          return mockFrame[i - 1u]++;
        }
        return mockFrame[i - 1u];
      }
    }
    if (cfg.gdscCfgOff && pa == kDispCc + cfg.gdscCfgOff) {
      const bool collapsed = (regs[kDispCc + kCcMdssGdsc] & kGdscCollapse) != 0u;
      if (collapsed) return forceGdscDownTimeout ? 0u : kGdscCfgDown;
      return forceGdscUpTimeout ? 0u : kGdscCfgUp;
    }
    if (pa == kDispCc + kCcMdssGdsc && !cfg.gdscCfgOff) {
      const bool collapsed = (regs[pa] & kGdscCollapse) != 0u;
      if (collapsed) return forceGdscDownTimeout ? (regs[pa] | (1u << 31)) : (regs[pa] & ~(1u << 31));
      return forceGdscUpTimeout ? (regs[pa] & ~(1u << 31)) : (regs[pa] | (1u << 31));
    }
    for (unsigned p = 0; p < 2u; ++p) {
      if ((cfg.pllMask & (1u << p)) && pa == kDispCc + cfg.pllBase[p] + kPllMode) {
        const uint32_t v = regs[pa];
        const bool run = (regs[kDispCc + cfg.pllBase[p] + kPllOpmode] & kPllRun) != 0u;
        if (run) {
          ++pllLockPolls;
          pllLockReads.push_back(pa);
          if (forcePllNoLock) return v & ~kPllLockDet;
          return v | kPllLockDet;
        }
        return v;
      }
    }
    for (unsigned r = 0; r < kRcgCount; ++r) {
      if (cfg.rcg[r] && pa == kDispCc + cfg.rcg[r]) {
        return regs[pa] & ~(kRcgUpdate | kRcgRootOff);
      }
    }
    const auto it = regs.find(pa);
    return it != regs.end() ? it->second : 0u;
  }

  bool wr(uint64_t pa, uint32_t v)
  {
    if (!storeAllowed(pa, cfg)) {
      refused.push_back(pa);
      return false;
    }
    if (corruptDpuOnWrite && pa == corruptDpuAddr) {
      regs[pa] = corruptDpuVal;
      return true;
    }
    ++writeSeq;
    if (pa == slices::ctlReg(0u, kCtlFlush)) lastCtlFlushWriteIdx = writeSeq;
    if (pa == slices::ctlReg(0u, kCtlStart)) {
      ctlStartWriteIdx = writeSeq;
      ctlStartVal = v;
    }
    if (pa == slices::ctlReg(0u, kCtlDspp0Flush)) ctlDspp0FlushWriteIdx = writeSeq;
    if (pa == slices::ctlReg(0u, kCtlSwReset) && (v & 1u)) {
      ctlSwResetSeen = true;
      ++ctlSwResetCount;
      lastCtlSwResetWriteIdx = writeSeq;
      const uint64_t cb = kMdp + kCtlBase;
      for (uint32_t w : kCtlWords) regs[cb + w] = 0u;
      for (unsigned lm = 0; lm < kLmCount; ++lm) {
        regs[cb + kCtlLayerBase + 4u * lm] = 0u;
        regs[cb + kCtlLayerExtBase + 4u * lm] = 0u;
        regs[cb + kCtlLayerExt2Base + 4u * lm] = 0u;
        regs[cb + kCtlLayerExt3Base + 4u * lm] = 0u;
        regs[cb + kCtlLayerExt4Base + 4u * lm] = 0u;
      }
      regs[slices::ctlReg(0u, kCtlFlush)] = 0u;
    }
    if (pa == kVbif + kVbifAxiHalt0) {
      if (v & 1u) vbifHaltAssertUs = us;
      else ++vbifHaltDeassertCount;
    }
    for (unsigned i = 0; i < 2u; ++i) {
      if (pa == slices::intfReg(i + 1u, kIntfEn)) {
        intfEnWriteIdx[i] = writeSeq;
        if (v == 0u) {
          intfStopOrder[i] = writeSeq;
          if (i == 0u) intf1DisableUs = us;
        } else {
          if (i == 0u) ctlFlushIntfStartUs = us;
          ++intfEnRestartCount[i];
        }
      }
    }
    if (pa == kDsiPhy[0] + kPhyPllCntrl && v == 1u) pllStartWriteIdx = writeSeq;
    if (pa == kDsiPll[1] + kPllOutdivRate) slaveOutdivWriteIdx = writeSeq;
    if (pa == kDsiPhy[1] + kPhyClkCfg0) slaveClkCfg0WriteIdx = writeSeq;
    if (pa == kDsiPhy[1] + kPhyClkCfg1 && !slaveClkCfg1WriteIdx) slaveClkCfg1WriteIdx = writeSeq;
    if (pa == kDsiPll[1] + kPllPerfOptimize) slavePerfOptWriteIdx = writeSeq;
    for (unsigned l = 0; l < 2u; ++l) {
      if (pa == kDsi[l] + kDsiRdbkDataCtrl) {
        ++dsi01d4WriteCount[l];
        if (dsi01d4ReadOnly && l == 0u) return true;   // simulate RO COUNT bits in DSI_RDBK_DATA_CTRL
      }
    }
    if (pa == kDispCc + kCcEsc0 && forceLinkBranchOffFail && !v) {
      return false;
    }
    regs[pa] = v;
    if (pa == pinIo(kO81ResetGpio) && !(v & kPinOut) && pinLog.empty()) {
      linksDownAtReset = true;
      for (unsigned l = 0; l < 2; ++l)
        linksDownAtReset &= regs[kDsi[l] + kDsiCtrl] == 0 && regs[kDsiPhy[l] + kPhyCtrl0] == 0;
    }
    for (unsigned i = 0; i < 3u; ++i) {
      if (pa == pinIo(kO81Pins[i])) pinLog.push_back({kO81Pins[i], (v & kPinOut) != 0u});
    }
    if (pa == kDsi[0] + slices::kDsiTpgCtrl) tpgWordIdx = 0;
    // Capture DCS command byte sent on DSI0 FIFO (word 0 is header; word 1 byte 0 is cmd for long writes).
    if (pa == kDsi[0] + slices::kDsiTpgFifo && dcsLog.size() < 256u) {
      if (tpgWordIdx == 0u) {
        lastDsiHdr[0] = v;
        lastDsiCmd[0] = (v & 0x40000000u) ? 0x100u : (v & 0xffu);
      } else if (tpgWordIdx == 1u && lastDsiCmd[0] == 0x100u) {
        lastDsiCmd[0] = v & 0xffu;
      }
      ++tpgWordIdx;
    }
    if (forceGdscUpTimeout && pa >= kMdp && pa < kMdp + kMdpBytes) sawDpuWriteAfterGdscFail = true;
    if (pa == kDispCc + cfg.rcg[kRcgMdp] + 4u && v == 0u) {
      mdpBranchOffBeforePark = (regs[kDispCc + kCcMdp] & kCbcrEnable) == 0u;
    }
    if (pa == kDsi[0] + slices::kDsiTrigDma && v == 1u) {
      dcsLog.push_back(uint8_t(lastDsiCmd[0]));
      dcsHdrLog.push_back(lastDsiHdr[0]);
      if (forceDcsFailCmd >= 0 && int(lastDsiCmd[0]) == forceDcsFailCmd) {
        // Omit kIntDmaDone to simulate a failed DCS transfer on this command.
        regs[kDsi[0] + kDsiIntrCtrl] &= ~panel::kIntDmaDone;
      }
    }
    // Auto-clear RCG update bit.
    for (unsigned r = 0; r < kRcgCount; ++r) {
      if (cfg.rcg[r] && pa == kDispCc + cfg.rcg[r]) {
        regs[pa] = v & ~kRcgUpdate;
      }
    }
    return true;
  }

  bool vddio(bool on)
  {
    if (!on && forceVddioOffFail) return false;
    vddioLog.push_back(on);
    vddioState = on;
    return true;
  }
  bool dispRscMmcxVote(bool on)
  {
    if (!on && forceRscDropFail) return false;
    rscVoteLog.push_back(on);
    rscVoteState = on;
    if (!on && wipeOnRscDrop) {
      // Simulate MMCX collapse losing DISPCC PLL & DPU state.
      for (unsigned p = 0; p < 2u; ++p) {
        regs[kDispCc + cfg.pllBase[p] + kPllMode] = kPllPcalNotDone;
        regs[kDispCc + cfg.pllBase[p] + kPllOpmode] = 0u;
        for (unsigned k = 0; k < kPllWordCount; ++k) regs[kDispCc + cfg.pllBase[p] + kPllWords[k]] = 0u;
      }
      for (unsigned r = 0; r < kRcgCount; ++r) {
        if (!cfg.rcg[r]) continue;
        for (unsigned k = 0; k < 3u; ++k) regs[kDispCc + cfg.rcg[r] + 8u + 4u * k] = 0u;
      }
      for (unsigned k = 0; k < kDpu.n; ++k) regs[kMdss + kDpu.off[k]] = 0u;
      regs[slices::intfReg(1u, kIntfEn)] = 0u;
      regs[slices::intfReg(2u, kIntfEn)] = 0u;
      regs[kMdp + kTopIntrEn] = 0u;
      regs[kMdp + kTopIntr2En] = 0u;
    }
    return true;
  }

  void delayUs(uint32_t d) { us += d; }
  void sleepMs(uint32_t ms) { us += uint64_t(ms) * 1000u; }
  uint64_t nowUs() const { return us; }
  uintptr_t irqOff() { return 0; }
  void irqRestore(uintptr_t) {}
};

void seedSm8635State(MockIo &io, const ColdConfig &cfg)
{
  io.cfg = cfg;
  for (unsigned g : kO81Pins) {
    io.regs[pinCfg(g)] = kPinOe;
    io.regs[pinIo(g)] = kPinOut;
  }
  io.regs[kDispCc + kCcAhb] = kCbcrEnable;
  io.regs[kDispCc + kCcMdp] = kCbcrEnable;
  io.regs[kDispCc + kCcVsync] = kCbcrEnable;
  io.regs[kDispCc + cfg.mdpLut] = kCbcrEnable;
  io.regs[kDispCc + kCcEsc0] = kCbcrEnable;
  io.regs[kDispCc + cfg.esc1] = kCbcrEnable;
  io.regs[kDispCc + kCcByte0] = kCbcrEnable;
  io.regs[kDispCc + kCcByte1] = kCbcrEnable;
  io.regs[kDispCc + kCcPclk0] = kCbcrEnable;
  io.regs[kDispCc + kCcPclk1] = kCbcrEnable;
  io.regs[kDispCc + kCcMdssGdsc] = 0xf822f800u;
  io.regs[kGcc + kGccDispHfAxi] = kCbcrEnable;
  io.regs[kDispCc + cfg.rcg[kRcgMdp] + 4u] = 0x00000105u;   // live winZ22/winZ23-16k: PLL0, half-div 5
  io.regs[kDispCc + cfg.rcg[kRcgMdp] + 8u] = 0x11u;
  io.regs[kDispCc + cfg.rcg[kRcgMdp] + 12u] = 0x22u;
  io.regs[kDispCc + cfg.rcg[kRcgMdp] + 16u] = 0x33u;
  io.regs[kDispCc + cfg.rcg[kRcgAhb] + 4u] = (4u << kRcgSrcShift) | 1u;   // PLL1 (exercises dual-PLL restore)
  io.regs[kDispCc + cfg.rcg[kRcgAhb] + 8u] = 0x44u;
  io.regs[kDispCc + cfg.rcg[kRcgAhb] + 12u] = 0x55u;
  io.regs[kDispCc + cfg.rcg[kRcgAhb] + 16u] = 0x66u;
  for (unsigned p = 0; p < 2u; ++p) {
    io.regs[kDispCc + cfg.pllBase[p] + kPllMode] = 0xe0000005u;   // live winZ22-16k pll@0000 LOCKED
    io.regs[kDispCc + cfg.pllBase[p] + kPllOpmode] = kPllRun;
    for (unsigned k = 0; k < kPllWordCount; ++k) {
      io.regs[kDispCc + cfg.pllBase[p] + kPllWords[k]] =
          (k == 0u) ? 0x0044005du : (k == kPllUserCtlWord) ? 0x00000001u : (0x100u + 0x10u * p + k);
    }
  }
  for (unsigned l = 0; l < 2u; ++l) {
    io.regs[kDsi[l] + kDsiCtrl] = 0x1f3u;   // enabled + video + 4 data + clk lane
    io.regs[kDsi[l] + slices::kDsiTrigCtrl] = panel::kTrigDmaSw;
    io.regs[kDsi[l] + kDsiClkCtrl] = kDsiEnableClocks;
    io.regs[kDsi[l] + kDsiIntrCtrl] = kDsiIntrMasks;
    io.regs[kDsi[l] + kDsiActiveH] = (459u << 16) | 32u;
    io.regs[kDsi[l] + kDsiTotal] = (2309u << 16) | 571u;
    io.regs[kDsi[l] + kDsiLaneStatus] = kDsiLaneStopAll;
    io.regs[kDsiPhy[l] + kPhyClkCfg0] = 0x31u;
    io.regs[kDsiPhy[l] + kPhyClkCfg1] = 0x22u;
    io.regs[kDsiPhy[l] + kPhyRbuf] = 1u;
    io.regs[kDsiPhy[l] + kPhyCtrl0] = 0x7fu;
    io.regs[kDsiPhy[l] + kPhyCtrl3] = 0x1fu;
    io.regs[kDsiPll[l] + kPllOutdivRate] = 0x02u;
    io.regs[kDsiPll[l] + kPllPerfOptimize] = 0x03u;
    io.regs[kDsiPll[l] + kPllStatusOne] = l == 0u ? 1u : 0u;
  }
  // Minimal active CTL0 routing INTF1+INTF2 with VIG0+VIG1 staged via CTL_LAYER0.
  io.regs[kMdss + kMdssUbwcStatic] = kMdssUbwcStaticVal;
  io.regs[kMdss + kMdssUbwcCtrl2] = kMdssUbwcCtrl2Val;
  io.regs[kMdss + kMdssUbwcPredMode] = kMdssUbwcPredModeVal;
  io.regs[kMdp + kCtlBase + kCtlIntfActive] = slices::kIntfFlushDsi;
  io.regs[kMdp + kCtlBase + kCtlIntfMaster] = slices::kDsiIntfMaster;
  io.regs[kMdp + kCtlBase + kCtlFetchActive] = 0x00030000u;
  io.regs[kMdp + kCtlBase + kCtlLayerBase] = 0x0100002du;
  io.regs[slices::intfReg(1u, kIntfEn)] = 1u;
  io.regs[slices::intfReg(2u, kIntfEn)] = 1u;
  io.regs[kMdp + kTopIntrEn] = 0x14000000u;
  io.regs[kMdp + kTopIntr2En] = 0x00000055u;
}

void testZeroSm8750ConstantsInSources()
{
  const char *paths[] = {
      "drivers/soc/display/PianoDpu/DpuCold.h",
      "drivers/soc/display/PianoDpu/DpuColdLink.h",
  };
  const char *forbidden[] = {
      "TAYCAN_ELU",
      "csot_xn242",
      "dispcc-sm8750",
      "sm8750",
      "SM8750",
      "V7_2",
      "3nm",
      "0x8150",
      "0x8360",
      "0x8198",
      "0x81b4",
      "0x8020",
      "0x8048",
      "0xe07c",
      "0xe05c",
      "0xc00c",
      "0xc008",
  };
  for (const char *path : paths) {
    std::ifstream in(path);
    CHECK(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    for (const char *bad : forbidden) {
      if (text.find(bad) != std::string::npos) {
        fprintf(stderr, "FAIL: forbidden SM8750 token '%s' found in %s\n", bad, path);
        ++gFailures;
      }
    }
  }
}

void testSm8635AndO81Constants()
{
  CHECK(kO81ResetGpio == 2u);
  CHECK(kO81VspGpio == 74u);
  CHECK(kO81VsnGpio == 75u);
  CHECK(kO81ResetSeq[0].high == false && kO81ResetSeq[0].ms == 10u);
  CHECK(kO81ResetSeq[1].high == true && kO81ResetSeq[1].ms == 3u);
  CHECK(kO81ResetSeq[2].high == false && kO81ResetSeq[2].ms == 3u);
  CHECK(kO81ResetSeq[3].high == true && kO81ResetSeq[3].ms == 15u);
  CHECK(kDcsDeepStandby == 0x4fu);
  CHECK(kO81VdoBpp == 30u);
  CHECK(kO81ClockRateHz == 1189190000ULL);
  CHECK(kDispRsc == 0x0af20000ULL);
  CHECK(kDispRscTcsOffset == 0x1c00u);
  CHECK(kDispRscTcsStride == 0x150u);
  CHECK(kCcMdssGdsc == 0x9000u);
  CHECK(kCcMdssCoreInt2Gdsc == 0xb000u);
  CHECK(kCcAhb == 0x80a4u);
  CHECK(kCcMdp == 0x800cu);
  CHECK(kCcMdpRcg == 0x80d8u);
  CHECK(kCcMiscCmd == 0xf000u);
  CHECK(kVbifBytes == 0x1074u);

  // Verify DpuColdLink.h matches live O81 120 Hz FDT timings & clockrate.
  Image im{};
  CHECK(image(kModes[0], &im));
  CHECK(im.timing.htotal == 572u);
  CHECK(im.timing.vtotal == 2310u);
  CHECK(im.rate.pclkHz == kBoardLinkPixelClockHz);
  CHECK(im.rate.byteHz == 148648500ULL);
  const uint64_t diff = im.rate.bitHz > kO81TargetBitRateHz ? im.rate.bitHz - kO81TargetBitRateHz : kO81TargetBitRateHz - im.rate.bitHz;
  CHECK(diff <= 4000ULL);   // within 4 kHz of FDT 1,189,190,000 Hz
  CHECK(!kDsiPhyV52PllWordsVerified);

  // Verify DPU 10.0.1 word list excludes nonexistent DPU 12.0 CTL_LAYER_ACTIVE and dsc1 enc1.
  bool sawLayer0 = false, sawLayerActive = false, sawDsc1Enc1 = false;
  const uint32_t ctl0LayerActive = uint32_t(kMdp - kMdss) + kCtlBase + kCtlLayerActive;
  const uint32_t ctl0Layer0 = uint32_t(kMdp - kMdss) + kCtlBase + kCtlLayerBase;
  const uint32_t dsc1Enc1 = uint32_t(kMdp - kMdss) + kDscBase + kDscStride + kDscEnc[1];
  for (unsigned k = 0; k < kDpu.n; ++k) {
    if (kDpu.off[k] == ctl0Layer0) sawLayer0 = true;
    if (kDpu.off[k] == ctl0LayerActive) sawLayerActive = true;
    if (kDpu.off[k] == dsc1Enc1) sawDsc1Enc1 = true;
  }
  CHECK(sawLayer0);
  CHECK(!sawLayerActive);
  CHECK(!sawDsc1Enc1);
}

void testTwoLevelPanelSleepArgsAndGates()
{
  CHECK(resolvePanelSleepLevel(0u) == kPanelSleepOff);
  CHECK(resolvePanelSleepLevel(1u) == kPanelSleepLight);
  CHECK(resolvePanelSleepLevel(2u) == kPanelSleepCold);
  CHECK(resolvePanelSleepLevel(3u) == kPanelSleepLight);
  CHECK(resolvePanelSleepLevel(99u) == kPanelSleepLight);

  // Verify SM8635 daily defaults in SliceArgs: vrrMinHz defaults to 0 when piano-dpu-idle-refresh=0
  // (matching erhai fixedAttributes(120)), 60 for mode 1 (120<->60), and 30 for mode 2 (120<->60<->30).
  auto readNoneNum = [](const char *, void *, uint32_t) { return false; };
  auto readNoneStr = [](const char *, char *, uint32_t) { return false; };
  const slices::SliceArgs def = slices::readStartupArgs(readNoneNum, readNoneStr);
  CHECK(def.level == 2u);
  CHECK(def.vrrMinHz == 0u);
  CHECK(def.pcc == 2u);
  CHECK(def.pccNegative == 1u);
  CHECK(def.panel == 2u);
  CHECK(!def.panelTrace);
  CHECK(def.idleRefresh == 0u);

  auto readIdleOne = [](const char *name, void *buf, uint32_t bytes) {
    if (strcmp(name, "piano-dpu-idle-refresh") == 0 && bytes == sizeof(uint32_t)) {
      uint32_t one = 1u;
      memcpy(buf, &one, sizeof(one));
      return true;
    }
    return false;
  };
  const slices::SliceArgs idleOne = slices::readStartupArgs(readIdleOne, readNoneStr);
  CHECK(idleOne.idleRefresh == 1u && idleOne.vrrMinHz == 60u);

  auto readIdleTwo = [](const char *name, void *buf, uint32_t bytes) {
    if (strcmp(name, "piano-dpu-idle-refresh") == 0 && bytes == sizeof(uint32_t)) {
      uint32_t two = 2u;
      memcpy(buf, &two, sizeof(two));
      return true;
    }
    return false;
  };
  const slices::SliceArgs idleTwo = slices::readStartupArgs(readIdleTwo, readNoneStr);
  CHECK(idleTwo.idleRefresh == 2u && idleTwo.vrrMinHz == 30u);

  auto makeReader = [](uint32_t panelVal) {
    return [panelVal](const char *name, void *buf, uint32_t bytes) {
      if (strcmp(name, "piano-dpu-panel") == 0 && bytes == sizeof(uint32_t)) {
        memcpy(buf, &panelVal, sizeof(uint32_t));
        return true;
      }
      return false;
    };
  };
  const slices::SliceArgs lv0 = slices::readStartupArgs(makeReader(0u), readNoneStr);
  CHECK(lv0.panel == 0u && !lv0.panelTrace);
  const slices::SliceArgs lv1 = slices::readStartupArgs(makeReader(1u), readNoneStr);
  CHECK(lv1.panel == 1u && lv1.panelTrace);
  const slices::SliceArgs lv2 = slices::readStartupArgs(makeReader(2u), readNoneStr);
  CHECK(lv2.panel == 2u && !lv2.panelTrace);
  const slices::SliceArgs lv3 = slices::readStartupArgs(makeReader(3u), readNoneStr);
  CHECK(lv3.panel == 1u && !lv3.panelTrace);

  // Explicit =0 boot-args must override all sunk display defaults back to 0.
  auto readAllZero = [](const char *name, void *buf, uint32_t bytes) {
    if (bytes == sizeof(uint32_t) &&
        (!strcmp(name, "piano-dpu") || !strcmp(name, "piano-dpu-idle-refresh") ||
         !strcmp(name, "native-gop-display-vrr-min-hz") ||
         !strcmp(name, "native-gop-display-dyn-refresh") ||
         !strcmp(name, "piano-dpu-pcc") || !strcmp(name, "piano-dpu-panel"))) {
      uint32_t zero = 0u;
      memcpy(buf, &zero, sizeof(zero));
      return true;
    }
    return false;
  };
  const slices::SliceArgs zeroed = slices::readStartupArgs(readAllZero, readNoneStr);
  CHECK(zeroed.level == 0u && zeroed.vrrMinHz == 0u && zeroed.pcc == 0u && zeroed.pccNegative == 0u && zeroed.panel == 0u);
  CHECK(!zeroed.dynRefresh && !zeroed.dynIdle);
  CHECK(zeroed.ahbVote == 0u && !zeroed.wanted());

  // Explicit piano-dpu-pcc-negative=0 still overrides the default 1 when pcc >= 1.
  auto readNegZero = [](const char *name, void *buf, uint32_t bytes) {
    if (bytes == sizeof(uint32_t) && !strcmp(name, "piano-dpu-pcc-negative")) {
      uint32_t zero = 0u;
      memcpy(buf, &zero, sizeof(zero));
      return true;
    }
    return false;
  };
  const slices::SliceArgs negZero = slices::readStartupArgs(readNegZero, readNoneStr);
  CHECK(negZero.pcc == 2u && negZero.pccNegative == 0u);

  // Wave z84: native-gop-display-dyn-refresh + piano-dpu-dyn-idle interlock.
  auto readAutoStr = [](const char *name, char *buf, uint32_t bytes) {
    if (strcmp(name, "piano-dpu-refresh") == 0 && bytes >= 5u) {
      memcpy(buf, "auto", 5u);
      return true;
    }
    return false;
  };
  auto readDynOnly = [](const char *name, void *buf, uint32_t bytes) {
    if (bytes == sizeof(uint32_t) &&
        (!strcmp(name, "native-gop-display-dyn-refresh") || !strcmp(name, "piano-dpu-idle-refresh"))) {
      uint32_t one = 1u;
      memcpy(buf, &one, sizeof(one));
      return true;
    }
    return false;
  };
  const slices::SliceArgs dynNoIdle = slices::readStartupArgs(readDynOnly, readAutoStr);
  CHECK(dynNoIdle.dynRefresh && !dynNoIdle.dynIdle);
  CHECK(!dynNoIdle.autoRefreshAllowed());
  CHECK(!dynNoIdle.idleRefreshAllowed());

  auto readDynWithIdle = [](const char *name, void *buf, uint32_t bytes) {
    if (bytes == sizeof(uint32_t) &&
        (!strcmp(name, "native-gop-display-dyn-refresh") ||
         !strcmp(name, "piano-dpu-dyn-idle") ||
         !strcmp(name, "piano-dpu-idle-refresh"))) {
      uint32_t one = 1u;
      memcpy(buf, &one, sizeof(one));
      return true;
    }
    return false;
  };
  const slices::SliceArgs dynWithIdle = slices::readStartupArgs(readDynWithIdle, readAutoStr);
  CHECK(dynWithIdle.dynRefresh && dynWithIdle.dynIdle);
  CHECK(dynWithIdle.autoRefreshAllowed());
  CHECK(dynWithIdle.idleRefreshAllowed());

  // Default boot (without explicit native-gop-display-dyn-refresh) aligns with NativeGopDisplay:
  // dynRefresh defaults to 1 when native-gop-display-modes defaults to 1, engaging the dyn-idle interlock,
  // and defaults to 0 when native-gop-display-modes=0.
  const slices::SliceArgs defaultAutoIdle = slices::readStartupArgs(readIdleOne, readAutoStr);
  CHECK(defaultAutoIdle.dynRefresh && !defaultAutoIdle.dynIdle);
  CHECK(!defaultAutoIdle.autoRefreshAllowed());
  CHECK(!defaultAutoIdle.idleRefreshAllowed());

  auto readSingleModeIdle = [](const char *name, void *buf, uint32_t bytes) {
    if (bytes == sizeof(uint32_t) && !strcmp(name, "native-gop-display-modes")) {
      uint32_t zero = 0u;
      memcpy(buf, &zero, sizeof(zero));
      return true;
    }
    if (bytes == sizeof(uint32_t) && !strcmp(name, "piano-dpu-idle-refresh")) {
      uint32_t one = 1u;
      memcpy(buf, &one, sizeof(one));
      return true;
    }
    return false;
  };
  const slices::SliceArgs singleModeIdle = slices::readStartupArgs(readSingleModeIdle, readAutoStr);
  CHECK(!singleModeIdle.dynRefresh && !singleModeIdle.dynIdle);
  CHECK(singleModeIdle.autoRefreshAllowed());
  CHECK(singleModeIdle.idleRefreshAllowed());

  // Default ColdConfig MUST now pass all 4 SM8635 hardware-verification gates (winZ23-16k decoded).
  const ColdConfig liveCfg{};
  CHECK(kCliffsPllOffsetsVerified);
  CHECK(kCliffsAuxClocksVerified);
  CHECK(kCliffsGdscCfgVerified);
  CHECK(kO81InitCommandsVerified);
  CHECK(liveCfg.pllBase[0] == 0x0000u && liveCfg.pllBase[1] == 0x1000u && liveCfg.pllMask == 0x3u);
  CHECK(liveCfg.rcg[kRcgPclk0] == 0x80a8u);
  CHECK(liveCfg.rcg[kRcgPclk1] == 0x80c0u);
  CHECK(liveCfg.rcg[kRcgMdp] == 0x80d8u);
  CHECK(liveCfg.rcg[kRcgVsync] == 0x80f0u);
  CHECK(liveCfg.rcg[kRcgByte0] == 0x8108u);
  CHECK(liveCfg.rcg[kRcgByte1] == 0x8124u);
  CHECK(liveCfg.rcg[kRcgEsc0] == 0x8140u);
  CHECK(liveCfg.rcg[kRcgEsc1] == 0x8158u);
  CHECK(liveCfg.rcg[kRcgAhb] == 0x82e8u);
  CHECK(liveCfg.byteDiv[0] == 0x8120u && liveCfg.byteDiv[1] == 0x813cu);
  CHECK(liveCfg.byteIntf[0] == 0x802cu && liveCfg.byteIntf[1] == 0x8034u);
  CHECK(liveCfg.esc1 == 0x803cu);
  CHECK(liveCfg.mdpLut == 0u);
  CHECK(liveCfg.aonCount == 0u);
  CHECK(liveCfg.gdscCfgOff == 0x9004u);
  CHECK(fullColdAvailable(liveCfg));
  CHECK(fullColdGateReason(liveCfg) == nullptr);

  // Verify zero overlap among all 9 RCG [base, base+0x10] windows and both byteDiv registers.
  for (unsigned i = 0; i < kRcgCount; ++i) {
    const uint32_t a0 = liveCfg.rcg[i], a1 = a0 + 0x10u;
    for (unsigned j = i + 1u; j < kRcgCount; ++j) {
      const uint32_t b0 = liveCfg.rcg[j], b1 = b0 + 0x10u;
      CHECK(a1 < b0 || b1 < a0);
    }
    for (uint32_t div : liveCfg.byteDiv) {
      CHECK(div < a0 || div > a1);
    }
  }

  // Incomplete ColdConfig (missing AHB RCG) MUST still fail closed.
  ColdConfig brokenCfg = liveCfg;
  brokenCfg.rcg[kRcgAhb] = 0u;
  CHECK(!fullColdAvailable(brokenCfg));
  CHECK(fullColdGateReason(brokenCfg) != nullptr);
  MockIo io;
  Snapshot snap;
  const char *why = nullptr;
  CHECK(!capture(io, brokenCfg, kMdssDepth, snap, &why));
  CHECK(why != nullptr);

  // Store guard allows verified SM8635 offsets and rejects ambiguous/idle/non-CBCR/DP/RSCC/AON words.
  const ColdConfig testCfg = makeTestCfg();
  CHECK(storeAllowed(pinIo(2u), testCfg));
  CHECK(storeAllowed(pinIo(74u), testCfg));
  CHECK(storeAllowed(pinIo(75u), testCfg));
  CHECK(!storeAllowed(pinIo(98u), testCfg));
  CHECK(!storeAllowed(pinIo(117u), testCfg));
  CHECK(!storeAllowed(pinIo(118u), testCfg));
  CHECK(!storeAllowed(kRegDma, testCfg));
  CHECK(!storeAllowed(kSmmu, testCfg));
  CHECK(!storeAllowed(kGcc + kGccDispAhb, testCfg));
  CHECK(storeAllowed(kGcc + kGccDispHfAxi, testCfg));
  CHECK(storeAllowed(kDispCc + kCcByte0Intf, testCfg));
  CHECK(storeAllowed(kDispCc + kCcByte1Intf, testCfg));
  CHECK(storeAllowed(kDispCc + kCcEsc1, testCfg));
  CHECK(storeAllowed(kDispCc + kCcByte0Div, testCfg));
  CHECK(storeAllowed(kDispCc + kCcByte1Div, testCfg));
  CHECK(storeAllowed(kDispCc + kCcEsc0Rcg, testCfg));
  CHECK(storeAllowed(kDispCc + kCcEsc1Rcg, testCfg));
  CHECK(storeAllowed(kDispCc + kCcAhbRcg, testCfg));
  CHECK(!storeAllowed(kDispCc + 0x8010u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0x8014u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0x801cu, testCfg));
  CHECK(!storeAllowed(kDispCc + 0x8020u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0x8040u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0x8170u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0x82d0u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0xc008u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0xc00cu, testCfg));
  CHECK(!storeAllowed(kDispCc + 0xe040u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0xe054u, testCfg));
  CHECK(!storeAllowed(kDispCc + 0xe074u, testCfg));
}

void testFullColdOffOnAndSnapshotVerify()
{
  const ColdConfig cfg = makeTestCfg();
  MockIo io;
  seedSm8635State(io, cfg);

  Snapshot snap;
  const char *why = nullptr;
  CHECK(capture(io, cfg, kMdssDepth, snap, &why));
  CHECK(snap.valid && snap.ccUse == 0x3u);

  const Report off = powerOff(io, cfg, snap);
  CHECK(off.ok);
  CHECK(off.reached == kMdssDepth);
  CHECK(off.rscVoteDropped);
  CHECK(io.mdpBranchOffBeforePark);
  CHECK(!io.rscVoteState && !io.vddioState);
  CHECK(io.dcsLog.size() == 3u && io.dcsLog[0] == 0x28u && io.dcsLog[1] == 0x10u && io.dcsLog[2] == 0x4fu);
  CHECK(io.linksDownAtReset);
  CHECK(io.pinLog.size() == 3u);
  CHECK(io.pinLog[0].first == 2u && !io.pinLog[0].second);
  CHECK(io.pinLog[1].first == 75u && !io.pinLog[1].second);
  CHECK(io.pinLog[2].first == 74u && !io.pinLog[2].second);
  CHECK(io.refused.empty());

  io.dcsLog.clear();
  io.dcsHdrLog.clear();
  io.pinLog.clear();
  const Report on = powerOn(io, cfg, snap, kMdssDepth);
  CHECK(on.ok);
  CHECK(io.rscVoteState && io.vddioState);
  CHECK(on.pllChecked && on.phyChecked && on.dsiChecked && on.dpuChecked);
  CHECK(!on.snapshotMismatch && !on.fallbackToLight);
  CHECK(on.diffs == 0u && on.dpuDiffer == 0u && on.pllDiffer[0] == 0u && on.pllDiffer[1] == 0u &&
        on.phyDiffer[0] == 0u && on.phyDiffer[1] == 0u);
  CHECK(on.diag.lp11Checked && on.diag.lp11Ok);
  CHECK(on.diag.lanePreReset[0] == kDsiLaneStopAll && on.diag.lanePreReset[1] == kDsiLaneStopAll);
  CHECK(io.dcsHdrLog.size() == kO81InitCommandCount120 + 2u);
  for (uint32_t hdr : io.dcsHdrLog) {
    CHECK((hdr & 0xc0ff0000u) == 0xc0390000u);   // every O81 wake command uses dtype=0x39 DCS Long Write
  }
  CHECK(io.pinLog.size() == 6u);
  // VSP 74 high, VSN 75 high, then 4-step O81 reset sequence (0, 1, 0, 1).
  CHECK(io.pinLog[0].first == 74u && io.pinLog[0].second);
  CHECK(io.pinLog[1].first == 75u && io.pinLog[1].second);
  CHECK(io.pinLog[2].first == 2u && !io.pinLog[2].second);
  CHECK(io.pinLog[3].first == 2u && io.pinLog[3].second);
  CHECK(io.pinLog[4].first == 2u && !io.pinLog[4].second);
  CHECK(io.pinLog[5].first == 2u && io.pinLog[5].second);
  // 106 O81 init cmds + 0x11 sleep-out + 0x29 display-on.
  CHECK(io.dcsLog.size() == kO81InitCommandCount120 + 2u);
  CHECK(io.dcsLog[0] == 0xffu);
  CHECK(io.dcsLog[kO81InitCommandCount120 - 2u] == 0xb3u);
  CHECK(io.dcsLog[kO81InitCommandCount120 - 1u] == 0xb2u);
  CHECK(io.dcsLog[kO81InitCommandCount120] == 0x11u && io.dcsLog[kO81InitCommandCount120 + 1u] == 0x29u);
  CHECK(io.regs[kDispCc + cfg.pllBase[0] + kPllWords[0]] == 0x0044005du);   // CAL_L=0x44, L=0x5d preserved
  CHECK(io.regs[kDispCc + cfg.pllBase[0] + kPllUserCtl] == 0x00000001u);    // exact USER_CTL bit 0 preserved (not 0x7)
  CHECK(io.regs[kDispCc + cfg.rcg[kRcgMdp] + 8u] == 0x11u);
  CHECK(io.regs[kDispCc + cfg.rcg[kRcgMdp] + 12u] == 0x22u);
  CHECK(io.regs[kDispCc + cfg.rcg[kRcgMdp] + 16u] == 0x33u);
  CHECK(io.regs[kDispCc + cfg.rcg[kRcgAhb] + 8u] == 0x44u);
  CHECK(io.regs[kDispCc + cfg.rcg[kRcgAhb] + 12u] == 0x55u);
  CHECK(io.regs[kDispCc + cfg.rcg[kRcgAhb] + 16u] == 0x66u);
  // Active DSI INTF1/2 engines must be restored strictly AFTER CTL_FLUSH.
  CHECK(snap.intfEn[0] == 1u && snap.intfEn[1] == 1u);
  CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 1u);
  CHECK(io.regs[slices::intfReg(2u, kIntfEn)] == 1u);
  CHECK(io.lastCtlFlushWriteIdx > 0u);
  CHECK(io.intfEnWriteIdx[0] > io.lastCtlFlushWriteIdx);
  CHECK(io.intfEnWriteIdx[1] > io.lastCtlFlushWriteIdx);
  // interruptsOn() restores top interrupt enables captured before collapse.
  CHECK(io.regs[kMdp + kTopIntrEn] == 0u && io.regs[kMdp + kTopIntr2En] == 0u);
  interruptsOn(io, snap);
  CHECK(io.regs[kMdp + kTopIntrEn] == 0x14000000u);
  CHECK(io.regs[kMdp + kTopIntr2En] == 0x00000055u);
  CHECK(io.refused.empty());
}

void testO81TablesAndDtsProvenance()
{
  // Verify structured off-command and timing-switch tables.
  CHECK(kO81OffCommands[0].cmd == 0x28u && kO81OffCommands[0].waitMs == 20u);
  CHECK(kO81OffCommands[1].cmd == 0x10u && kO81OffCommands[1].waitMs == 100u);
  CHECK(kO81OffCommands[2].cmd == 0x4fu && kO81OffCommands[2].waitMs == 0u);
  CHECK(kO81TimingSwitch120[0].reg == 0xffu && kO81TimingSwitch120[0].val == 0x10u);
  CHECK(kO81TimingSwitch120[1].reg == 0xfbu && kO81TimingSwitch120[1].val == 0x01u);
  CHECK(kO81TimingSwitch120[2].reg == 0xb2u && kO81TimingSwitch120[2].val == 0x91u);
  CHECK(kO81TimingSwitch120[3].reg == 0xb3u && kO81TimingSwitch120[3].val == 0x40u);
  CHECK(kO81TimingSwitch144[2].reg == 0xb2u && kO81TimingSwitch144[2].val == 0x00u);
  CHECK(kO81TimingSwitch144[3].reg == 0xb3u && kO81TimingSwitch144[3].val == 0x00u);
  CHECK(kO81TimingSwitch90[2].reg == 0xb2u && kO81TimingSwitch90[2].val == 0x00u);
  CHECK(kO81TimingSwitch90[3].reg == 0xb3u && kO81TimingSwitch90[3].val == 0x80u);

  // Verify every single command in kO81InitCommands120 encodes cleanly with panel::dcsWrite().
  const OnCommands oc = o81OnCommands120();
  CHECK(oc.count == 106u);
  const uint8_t *p = oc.data;
  size_t off = 0;
  for (unsigned i = 0; i < oc.count; ++i) {
    CHECK(off < sizeof(kO81InitCommands120));
    const unsigned len = p[0];
    CHECK(len >= 1u && len <= 28u);
    CHECK(off + 1u + len <= sizeof(kO81InitCommands120));
    panel::Packet pkt;
    CHECK(panel::dcsWrite(p + 1u, len, &pkt));
    off += 1u + len;
    p += 1u + len;
  }
  CHECK(off == sizeof(kO81InitCommands120));
  // Verify exact tail writes: 0xb3 0x40, 0xb2 0x91.
  CHECK(kO81InitCommands120[sizeof(kO81InitCommands120) - 6] == 2u);
  CHECK(kO81InitCommands120[sizeof(kO81InitCommands120) - 5] == 0xb3u);
  CHECK(kO81InitCommands120[sizeof(kO81InitCommands120) - 4] == 0x40u);
  CHECK(kO81InitCommands120[sizeof(kO81InitCommands120) - 3] == 2u);
  CHECK(kO81InitCommands120[sizeof(kO81InitCommands120) - 2] == 0xb2u);
  CHECK(kO81InitCommands120[sizeof(kO81InitCommands120) - 1] == 0x91u);

  // If the extracted CSOT O81 DTS path is provided via MUYU_O81_DTS, verify byte-for-byte parity.
  const char *dtsPath = getenv("MUYU_O81_DTS");
  std::ifstream in(dtsPath && dtsPath[0] ? dtsPath : "");
  if (dtsPath && dtsPath[0] && in.good()) {
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    const size_t t120 = text.find("timing@120");
    CHECK(t120 != std::string::npos);
    const size_t key = text.find("qcom,mdss-dsi-on-command = [", t120);
    CHECK(key != std::string::npos);
    const size_t open = text.find('[', key);
    const size_t close = text.find(']', open);
    CHECK(open != std::string::npos && close != std::string::npos);
    std::istringstream hs(text.substr(open + 1, close - open - 1));
    std::vector<uint8_t> dtsRaw;
    std::string tok;
    while (hs >> tok) dtsRaw.push_back(uint8_t(strtoul(tok.c_str(), nullptr, 16)));
    CHECK(dtsRaw.size() == 998u);

    std::vector<uint8_t> rebuilt;
    const uint8_t *q = kO81InitCommands120;
    for (unsigned i = 0; i < kO81InitCommandCount120; ++i) {
      const unsigned len = q[0];
      const uint8_t ack = (q[1] == 0xdfu || q[1] == 0x88u || q[1] == 0x67u || q[1] == 0xb2u) ? 0x00u : 0x40u;
      rebuilt.insert(rebuilt.end(), {0x39u, 0x00u, 0x00u, ack, 0x00u, uint8_t(len >> 8), uint8_t(len & 0xffu)});
      rebuilt.insert(rebuilt.end(), q + 1u, q + 1u + len);
      q += 1u + len;
    }
    // Append trailing DCS 0x11 (wait 120 ms) and 0x29 (wait 0 ms) from DTS.
    rebuilt.insert(rebuilt.end(), {0x39u, 0x00u, 0x00u, 0x00u, 0x78u, 0x00u, 0x01u, 0x11u});
    rebuilt.insert(rebuilt.end(), {0x39u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x01u, 0x29u});
    CHECK(rebuilt == dtsRaw);
  }
}

void testSnapshotMismatchAndRollback()
{
  const ColdConfig cfg = makeTestCfg();

  // 1. DPU snapshot mismatch after wake -> ok=false, fallbackToLight=true, diff captured.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.corruptDpuOnWrite = true;
    io.corruptDpuAddr = kMdp + kCtlBase + kCtlIntfMaster;
    io.corruptDpuVal = 0x12345678u;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok);
    CHECK(on.snapshotMismatch);
    CHECK(on.fallbackToLight);
    CHECK(on.dpuDiffer == 1u && on.diffs == 1u);
    CHECK(on.diff[0].block == 2u && on.diff[0].now == 0x12345678u);
    CHECK(strcmp(on.mismatchDomain, "dpu") == 0);
    CHECK(on.mismatchAddr == uint32_t(kMdp - kMdss) + kCtlBase + kCtlIntfMaster);
    CHECK(on.mismatchGot == 0x12345678u);
    CHECK(on.mismatchCount == 1u);
    CHECK(strcmp(on.mismatches[0].domain, "dpu") == 0);
    CHECK(on.mismatches[0].addr == on.mismatchAddr);
    CHECK(on.mismatches[0].want == on.mismatchWant);
    CHECK(on.mismatches[0].got == 0x12345678u);
    char sum[256];
    char reason[256];
    CHECK(formatMismatchSummary(on, sum, sizeof sum) > 0u);
    CHECK(strstr(sum, "dpu addr=0x") != nullptr);
    CHECK(strstr(sum, "got=0x12345678 (count=1)") != nullptr);
    CHECK(formatFailReason(on, on.failed, reason, sizeof reason) > 0u);
    CHECK(strstr(reason, "post-wake snapshot mismatch: dpu addr=0x") != nullptr);
    CHECK(strstr(reason, "got=0x12345678 (count=1)") != nullptr);
  }

  // 2. Lucid EVO PLL snapshot mismatch -> ok=false, fallbackToLight=true.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.corruptPllOnRead = true;
    io.corruptPllAddr = kDispCc + cfg.pllBase[0] + kPllWords[0];
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok);
    CHECK(on.snapshotMismatch && on.fallbackToLight);
    CHECK(on.pllDiffer[0] >= 1u);
    CHECK(strcmp(on.mismatchDomain, "pll") == 0);
    CHECK(on.mismatchAddr == cfg.pllBase[0] + kPllWords[0]);
    CHECK(on.mismatchGot == io.corruptPllVal);
    CHECK(on.mismatchCount == on.pllDiffer[0]);
  }

  // 2b. Multi-mismatch capture across dsi0/dsi1/pll/dpu (6 diffs -> first 4 persisted, count=6).
  {
    Report r;
    recordDiffAt(r, 0u, 0u, 0x024u, 0x024u, 0x00001111u, 0x00002222u);
    recordDiffAt(r, 0u, 1u, 0x028u, 0x028u, 0x00003333u, 0x00004444u);
    recordDiffAt(r, 1u, 0u, 0x010u, 0x0010u, 0x0044005du, 0x00000000u);
    recordDiffAt(r, 2u, 0u, 0x01004u, 0x01004u, 0xaaaaaaaau, 0xbbbbbbbbu);
    recordDiffAt(r, 2u, 0u, 0x01008u, 0x01008u, 0xccccccccu, 0xddddddddu);
    recordDiffAt(r, 2u, 0u, 0x0100cu, 0x0100cu, 0xeeeeeeeeu, 0xffffffffu);
    CHECK(r.snapshotMismatch);
    CHECK(r.mismatchCount == 6u);
    CHECK(strcmp(r.mismatchDomain, "dsi0") == 0);
    CHECK(r.mismatchAddr == 0x024u && r.mismatchWant == 0x1111u && r.mismatchGot == 0x2222u);
    CHECK(strcmp(r.mismatches[0].domain, "dsi0") == 0 && r.mismatches[0].addr == 0x024u);
    CHECK(strcmp(r.mismatches[1].domain, "dsi1") == 0 && r.mismatches[1].addr == 0x028u);
    CHECK(strcmp(r.mismatches[2].domain, "pll") == 0 && r.mismatches[2].addr == 0x0010u);
    CHECK(strcmp(r.mismatches[3].domain, "dpu") == 0 && r.mismatches[3].addr == 0x01004u);
    char sum[384];
    formatMismatchSummary(r, sum, sizeof sum);
    CHECK(strstr(sum, "dsi0 addr=0x00000024 want=0x00001111 got=0x00002222 (count=6)") != nullptr);
    CHECK(strstr(sum, "; dsi1 addr=0x00000028 want=0x00003333 got=0x00004444") != nullptr);
    CHECK(strstr(sum, "; pll addr=0x00000010 want=0x0044005d got=0x00000000") != nullptr);
    CHECK(strstr(sum, "; dpu addr=0x00001004 want=0xaaaaaaaa got=0xbbbbbbbb") != nullptr);
    CHECK(strstr(sum, "0x00001008") == nullptr);
    char small[32];
    formatMismatchSummary(r, small, sizeof small);
    CHECK(strlen(small) == sizeof small - 1u);
    Report clean;
    CHECK(formatMismatchSummary(clean, sum, sizeof sum) == 0u && sum[0] == '\0');
    CHECK(formatFailReason(clean, "no snapshot", sum, sizeof sum) > 0u && strcmp(sum, "no snapshot") == 0);
  }

  // 2c. verifyPllSnapshot reports kPllOpmode when only opmode prevents pllRunning().
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    io.regs[kDispCc + cfg.pllBase[0] + kPllOpmode] = kPllStandby;
    Report r;
    CHECK(!verifyPllSnapshot(io, cfg, snap, r));
    CHECK(r.mismatchCount == 1u);
    CHECK(strcmp(r.mismatchDomain, "pll") == 0);
    CHECK(r.mismatchAddr == cfg.pllBase[0] + kPllOpmode);
    CHECK(r.mismatchWant == kPllRun && r.mismatchGot == kPllStandby);
  }

  // 2d. SleepReply & WakeReply classification keeps awake skips / wake lockBusyOnly retries safe.
  {
    CHECK(panel::classifySleepReply(true, true, false, false) == panel::SleepReply::kOk);
    CHECK(panel::classifySleepReply(false, false, false, true) == panel::SleepReply::kBusy);
    CHECK(panel::classifySleepReply(false, false, false, false) == panel::SleepReply::kNotReady);
    CHECK(panel::classifySleepReply(false, false, true, false) == panel::SleepReply::kIoError);
    CHECK(panel::classifySleepReply(false, true, false, true) == panel::SleepReply::kIoError);
    CHECK(panel::classifyWakeReply(true, false, false, false) == panel::SleepReply::kOk);
    CHECK(panel::classifyWakeReply(false, true, true, true) == panel::SleepReply::kBusy);
    CHECK(panel::classifyWakeReply(false, true, false, true) == panel::SleepReply::kIoError);
    CHECK(panel::classifyWakeReply(false, true, true, false) == panel::SleepReply::kIoError);
    CHECK(panel::classifyWakeReply(false, false, true, true) == panel::SleepReply::kIoError);
  }

  // 3. Rollback on GDSC collapse timeout during powerOffWithRollback.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    io.forceGdscDownTimeout = true;
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(!off.ok);
    CHECK(off.rollbackAttempted);
    CHECK(off.rollbackOk);
    CHECK(off.fallbackToLight);
    CHECK(io.rscVoteState && io.vddioState);
  }

  // 4. Lucid EVO PLL lock timeout fails cleanly without leaving OUTCTRL asserted or PLL in RUN, and marks fallbackToLight.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.forcePllNoLock = true;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok);
    CHECK(on.fallbackToLight);
    CHECK(!(io.regs[kDispCc + cfg.pllBase[0] + kPllMode] & kPllOutctrl));
    CHECK(io.regs[kDispCc + cfg.pllBase[0] + kPllOpmode] == kPllStandby);
  }

  // 5. MDSS GDSC power-up timeout fails cleanly, marks fallbackToLight, and never writes DPU registers behind dead GDSC.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.forceGdscUpTimeout = true;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok);
    CHECK(on.fallbackToLight);
    CHECK(!io.sawDpuWriteAfterGdscFail);
  }

  // 6. O81 init command failure during wake aborts before 0x11/0x29 and marks fallbackToLight.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.dcsLog.clear();
    io.forceDcsFailCmd = 0x91;   // DSC PPS command inside the 106-command O81 table
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok);
    CHECK(on.fallbackToLight);
    CHECK(on.dcsFailed >= 1u);
    CHECK(on.lastDcs == 0x91u);
    CHECK(!io.dcsLog.empty() && io.dcsLog.back() == 0x91u);
    CHECK(io.dcsLog.size() < kO81InitCommandCount120);
  }

  // 7. INTF timing engine failing to assert INTF_STATUS bit 0 after cold wake fails cleanly with fallbackToLight.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.forceIntfNoStart = true;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok);
    CHECK(on.fallbackToLight);
    CHECK(strstr(on.failed, "INTF timing engine") != nullptr);
  }
}

void testLiveWinZ23DispccRoundTrip()
{
  const ColdConfig cfg{};   // real default SM8635 config (allowUnverified=false)
  MockIo io;
  seedSm8635State(io, cfg);

  // Overwrite dispcc state with verbatim winZ23-16k MuyuDispccProbe readout.
  io.regs[kDispCc + 0x9000u] = 0xf822f800u;
  io.regs[kDispCc + 0x9004u] = 0x04070000u;
  io.regs[kDispCc + 0xb000u] = 0x0022f801u;
  io.regs[kDispCc + 0xb004u] = 0x04088000u;

  // PLL0 active & locked (1800 MHz), PLL1 standby (untouched).
  const uint32_t pll0[11] = {0xe0000005u, 0x00000001u, 0x0044005du, 0x0000c000u, 0x00000001u, 0x00000005u,
                             0x20485699u, 0x00182261u, 0x82aa299cu, 0x00000000u, 0x00000003u};
  const uint32_t pll1[11] = {0x00000100u, 0x00000000u, 0x00000000u, 0x00000000u, 0x00000001u, 0x00000805u,
                             0x20485699u, 0x00182261u, 0x82aa299cu, 0x00000000u, 0x00000000u};
  const uint32_t pllOffs[11] = {0x00u, 0x04u, 0x10u, 0x14u, 0x18u, 0x1cu, 0x20u, 0x24u, 0x28u, 0x2cu, 0x30u};
  for (unsigned i = 0; i < 11u; ++i) {
    io.regs[kDispCc + 0x0000u + pllOffs[i]] = pll0[i];
    io.regs[kDispCc + 0x1000u + pllOffs[i]] = pll1[i];
  }

  // Exact RCG2s & byte dividers.
  io.regs[kDispCc + kCcPclk0Rcg + 4u] = 0x00002100u;
  io.regs[kDispCc + kCcPclk0Rcg + 8u] = 0x00000002u;
  io.regs[kDispCc + kCcPclk0Rcg + 12u] = 0x000000feu;
  io.regs[kDispCc + kCcPclk0Rcg + 16u] = 0x000000fdu;
  io.regs[kDispCc + kCcPclk1Rcg + 4u] = 0x00002100u;
  io.regs[kDispCc + kCcPclk1Rcg + 8u] = 0x00000002u;
  io.regs[kDispCc + kCcPclk1Rcg + 12u] = 0x000000feu;
  io.regs[kDispCc + kCcPclk1Rcg + 16u] = 0x000000fdu;
  io.regs[kDispCc + kCcMdpRcg + 4u] = 0x00000105u;
  io.regs[kDispCc + kCcMdpRcg + 8u] = 0u;
  io.regs[kDispCc + kCcMdpRcg + 12u] = 0u;
  io.regs[kDispCc + kCcMdpRcg + 16u] = 0u;
  io.regs[kDispCc + kCcVsyncRcg + 4u] = 0x00000001u;
  io.regs[kDispCc + kCcByte0Rcg + 4u] = 0x00000201u;
  io.regs[kDispCc + kCcByte0Div] = 0x00000001u;
  io.regs[kDispCc + kCcByte1Rcg + 4u] = 0x00000201u;
  io.regs[kDispCc + kCcByte1Div] = 0x00000001u;
  io.regs[kDispCc + kCcEsc0Rcg] = 0u;
  io.regs[kDispCc + kCcEsc0Rcg + 4u] = 0u;
  io.regs[kDispCc + kCcEsc1Rcg] = 0u;
  io.regs[kDispCc + kCcEsc1Rcg + 4u] = 0u;
  io.regs[kDispCc + kCcAhbRcg + 4u] = 0x00000001u;
  io.regs[kDispCc + kCcAhbRcg + 8u] = 0u;
  io.regs[kDispCc + kCcAhbRcg + 12u] = 0u;
  io.regs[kDispCc + kCcAhbRcg + 16u] = 0u;

  // Ambiguous non-CBCR words & RSCC/AON words (must stay completely untouched).
  io.regs[kDispCc + 0x8010u] = 0x00010c00u;
  io.regs[kDispCc + 0x8014u] = 0x03c82020u;
  io.regs[kDispCc + 0x801cu] = 0x00010c00u;
  io.regs[kDispCc + 0x8020u] = 0x03c82020u;
  io.regs[kDispCc + 0xc008u] = 0x00000001u;
  io.regs[kDispCc + 0xc00cu] = 0x00000001u;
  io.regs[kDispCc + 0xe040u] = 0x00000001u;
  io.regs[kDispCc + 0xe054u] = 0x00000001u;
  io.regs[kDispCc + 0xe074u] = 0x00000001u;

  // Only PLL0 is active (AHB runs off TCXO src=0).
  Snapshot snap;
  const char *why = nullptr;
  CHECK(capture(io, cfg, kMdssDepth, snap, &why));
  CHECK(snap.valid);
  CHECK(snap.ccUse == 0x1u);

  io.wipeOnRscDrop = true;
  const Report off = powerOff(io, cfg, snap);
  CHECK(off.ok && off.rscVoteDropped && io.refused.empty());
  CHECK(io.regs[kDispCc + 0x8010u] == 0x00010c00u);
  CHECK(io.regs[kDispCc + 0x8014u] == 0x03c82020u);
  CHECK(io.regs[kDispCc + 0x801cu] == 0x00010c00u);
  CHECK(io.regs[kDispCc + 0x8020u] == 0x03c82020u);
  CHECK(io.regs[kDispCc + 0xc008u] == 0x00000001u);
  CHECK(io.regs[kDispCc + 0xc00cu] == 0x00000001u);
  CHECK(io.regs[kDispCc + 0xe040u] == 0x00000001u);

  const Report on = powerOn(io, cfg, snap, kMdssDepth);
  CHECK(on.ok && !on.snapshotMismatch && !on.fallbackToLight && io.refused.empty());
  CHECK(io.regs[kDispCc + kCcPclk0Rcg + 4u] == 0x00002100u);
  CHECK(io.regs[kDispCc + kCcPclk0Rcg + 8u] == 0x00000002u);
  CHECK(io.regs[kDispCc + kCcPclk0Rcg + 12u] == 0x000000feu);
  CHECK(io.regs[kDispCc + kCcPclk0Rcg + 16u] == 0x000000fdu);
  CHECK(io.regs[kDispCc + kCcPclk1Rcg + 4u] == 0x00002100u);
  CHECK(io.regs[kDispCc + kCcPclk1Rcg + 8u] == 0x00000002u);
  CHECK(io.regs[kDispCc + kCcPclk1Rcg + 12u] == 0x000000feu);
  CHECK(io.regs[kDispCc + kCcPclk1Rcg + 16u] == 0x000000fdu);
  CHECK(io.regs[kDispCc + kCcMdpRcg + 4u] == 0x00000105u);
  CHECK(io.regs[kDispCc + kCcVsyncRcg + 4u] == 0x00000001u);
  CHECK(io.regs[kDispCc + kCcByte0Rcg + 4u] == 0x00000201u);
  CHECK(io.regs[kDispCc + kCcByte0Div] == 0x00000001u);
  CHECK(io.regs[kDispCc + kCcByte1Rcg + 4u] == 0x00000201u);
  CHECK(io.regs[kDispCc + kCcByte1Div] == 0x00000001u);
  CHECK(io.regs[kDispCc + kCcAhbRcg + 4u] == 0x00000001u);
  CHECK(io.regs[kDispCc + 0x0000u + kPllUserCtl] == 0x00000001u);
  CHECK(io.regs[kDispCc + 0x0000u + 0x10u] == 0x0044005du);
  CHECK(io.regs[kDispCc + 0x0000u + 0x14u] == 0x0000c000u);
  CHECK(io.regs[kDispCc + 0x8010u] == 0x00010c00u);
  CHECK(io.regs[kDispCc + 0xc008u] == 0x00000001u);
  CHECK(io.regs[kDispCc + 0xe074u] == 0x00000001u);
}

void testDsiRdbkDataCtrlExcluded()
{
  static_assert(!rebuiltAsRead(kDsiRdbkDataCtrl), "DSI_RDBK_DATA_CTRL must be excluded from rebuiltAsRead()");
  CHECK(!rebuiltAsRead(kDsiRdbkDataCtrl));
  CHECK(rebuiltAsRead(0x1d0u));
  CHECK(rebuiltAsRead(0x1b4u));

  const ColdConfig cfg = makeTestCfg();
  const uint32_t kWinZ26Val = 0x000e0000u;

  // winZ26b-16k silicon proof: dsi0 captures RO COUNT=0x0e (0x000e0000), dsi1 captures 0.
  // GDSC collapse clears 0x1d4 to 0, writes are dropped (RO). Wake must issue ZERO writes
  // to 0x1d4 and report ZERO mismatches across all other 61 DSI words.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    io.regs[kDsi[0] + kDsiRdbkDataCtrl] = kWinZ26Val;
    io.regs[kDsi[1] + kDsiRdbkDataCtrl] = 0u;
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.regs[kDsi[0] + kDsiRdbkDataCtrl] = 0u;
    io.regs[kDsi[1] + kDsiRdbkDataCtrl] = 0u;
    io.dsi01d4WriteCount[0] = io.dsi01d4WriteCount[1] = 0u;
    io.dsi01d4ReadOnly = true;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok && !on.snapshotMismatch && !on.fallbackToLight);
    CHECK(on.dsiDiffer[0] == 0u && on.dsiDiffer[1] == 0u && on.mismatchCount == 0u);
    CHECK(io.dsi01d4WriteCount[0] == 0u && io.dsi01d4WriteCount[1] == 0u);
    CHECK(on.dsi01d4[0].captured && !on.dsi01d4[0].reRestored);
    CHECK(on.dsi01d4[0].snap == kWinZ26Val && on.dsi01d4[0].preWrite == 0u);
    CHECK(on.dsi01d4[0].postWrite == 0u && on.dsi01d4[0].postShadow == 0u);
    CHECK(on.dsi01d4[0].postSwReset == 0u && on.dsi01d4[0].postHostReset == 0u && on.dsi01d4[0].postRestore == 0u);
    CHECK(on.dsi01d4[1].captured && !on.dsi01d4[1].reRestored);
    char buf[192];
    CHECK(formatDsi01d4Probe(on, buf, sizeof buf) > 0u);
    CHECK(strstr(buf, "d0(s=e0000 pre=0 pw=0 sh=0 sw=0 hr=0 rr=0 r=0)") != nullptr);
    CHECK(strstr(buf, "d1(s=0 pre=0 pw=0 sh=0 sw=0 hr=0 rr=0 r=0)") != nullptr);
    char small[24];
    CHECK(formatDsi01d4Probe(on, small, sizeof small) == sizeof small - 1u);
    Report empty;
    CHECK(formatDsi01d4Probe(empty, small, sizeof small) == 0u && small[0] == '\0');
  }

  // A real mismatch on another writable DSI word (0x1d0) MUST still fail honestly.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    io.regs[kDsi[0] + kDsiRdbkDataCtrl] = kWinZ26Val;
    io.regs[kDsi[0] + 0x1d0u] = 0x12345678u;
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.regs[kDsi[0] + kDsiRdbkDataCtrl] = 0u;
    io.dsi01d4WriteCount[0] = io.dsi01d4WriteCount[1] = 0u;
    io.dsi01d4ReadOnly = true;
    io.corruptDpuOnWrite = true;
    io.corruptDpuAddr = kDsi[0] + 0x1d0u;
    io.corruptDpuVal = 0u;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok && on.snapshotMismatch && on.fallbackToLight);
    CHECK(io.dsi01d4WriteCount[0] == 0u && io.dsi01d4WriteCount[1] == 0u);
    CHECK(on.dsiDiffer[0] == 1u && on.dsiDiffer[1] == 0u);
    CHECK(on.mismatchCount == 1u && strcmp(on.mismatchDomain, "dsi0") == 0);
    CHECK(on.mismatchAddr == 0x1d0u && on.mismatchWant == 0x12345678u && on.mismatchGot == 0u);
  }
}

void testDsi1SlaveProgramAndPhyVerify()
{
  const ColdConfig cfg = makeTestCfg();
  // 1. Slave PHY/PLL programmed BEFORE master PLL start, and non-zero slave DSICLK_SEL preserved across DIG_RESET.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    io.regs[kDsiPhy[0] + kPhyClkCfg1] = 0x21u;   // master DSICLK_SEL=1
    io.regs[kDsiPhy[1] + kPhyClkCfg1] = 0x22u;   // slave live snapshot DSICLK_SEL=2
    io.regs[kDsiPhy[0] + kPhyClkCfg0] = 0x31u;
    io.regs[kDsiPhy[1] + kPhyClkCfg0] = 0x31u;
    io.regs[kDsiPll[0] + kPllOutdivRate] = 0x05u;
    io.regs[kDsiPll[1] + kPllOutdivRate] = 0x05u;
    io.regs[kDsiPll[0] + kPllPerfOptimize] = 0x07u;
    io.regs[kDsiPll[1] + kPllPerfOptimize] = 0x07u;
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    // Simulate GDSC/PHY reset clearing slave regs before wake.
    io.regs[kDsiPll[1] + kPllOutdivRate] = 0u;
    io.regs[kDsiPll[1] + kPllPerfOptimize] = 0u;
    io.regs[kDsiPhy[1] + kPhyClkCfg0] = 0u;
    io.regs[kDsiPhy[1] + kPhyClkCfg1] = 0u;
    io.pllStartWriteIdx = io.slaveOutdivWriteIdx = io.slaveClkCfg0WriteIdx = io.slaveClkCfg1WriteIdx =
        io.slavePerfOptWriteIdx = 0u;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok && on.phyChecked && !on.snapshotMismatch);
    CHECK(io.pllStartWriteIdx > 0u);
    CHECK(io.slaveOutdivWriteIdx > 0u && io.slaveOutdivWriteIdx < io.pllStartWriteIdx);
    CHECK(io.slaveClkCfg0WriteIdx > 0u && io.slaveClkCfg0WriteIdx < io.pllStartWriteIdx);
    CHECK(io.slaveClkCfg1WriteIdx > 0u && io.slaveClkCfg1WriteIdx < io.pllStartWriteIdx);
    CHECK(io.slavePerfOptWriteIdx > 0u && io.slavePerfOptWriteIdx < io.pllStartWriteIdx);
    CHECK((io.regs[kDsiPhy[1] + kPhyClkCfg1] & kPhyDsiClkSel) == 0x2u);
    CHECK(io.regs[kDsiPll[1] + kPllOutdivRate] == 0x05u);
    CHECK(io.regs[kDsiPll[1] + kPllPerfOptimize] == 0x07u);
  }
  // 2. PHY/PLL snapshot mismatch on slave triggers fallbackToLight and records phy1/dsipll1 domain.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.corruptPllOnRead = true;
    io.corruptPllAddr = kDsiPll[1] + kPllOutdivRate;
    io.corruptPllVal = 0x99u;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok && on.snapshotMismatch && on.fallbackToLight);
    CHECK(on.phyDiffer[1] >= 1u);
    CHECK(strcmp(on.mismatchDomain, "dsipll1") == 0);
    CHECK(on.mismatchAddr == kPllOutdivRate && on.mismatchGot == 0x99u);
  }
  // 3. When s.phy[1] differs from master s.phy[0] on 0x010, 0x014 (slave DSICLK_SEL=0), 0x154, and 0x260,
  //    verifyPhyPllSnapshot() compares against expectedPhyPllProgram() (no false mismatch) while diag keeps raw snapshot.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    io.regs[kDsiPhy[0] + kPhyClkCfg0] = 0x31u;
    io.regs[kDsiPhy[1] + kPhyClkCfg0] = 0x101u;   // extra bit 8 preserved, pixel div 0xf0 from master (0x30) + bit 0
    io.regs[kDsiPhy[0] + kPhyClkCfg1] = 0x22u;    // master DSICLK_SEL=2
    io.regs[kDsiPhy[1] + kPhyClkCfg1] = 0x20u;    // slave snapshot DSICLK_SEL=0 -> inherits master 2
    io.regs[kDsiPll[0] + kPllOutdivRate] = 0x05u;
    io.regs[kDsiPll[1] + kPllOutdivRate] = 0x00u; // slave raw snapshot differs from master
    io.regs[kDsiPll[0] + kPllPerfOptimize] = 0x07u;
    io.regs[kDsiPll[1] + kPllPerfOptimize] = 0x01u; // slave raw snapshot differs from master
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok && on.phyChecked && !on.snapshotMismatch && !on.fallbackToLight);
    CHECK(on.phyDiffer[0] == 0u && on.phyDiffer[1] == 0u);
    CHECK(on.diag.phySnapClkCfg0[1] == 0x101u && on.diag.phyGotClkCfg0[1] == 0x131u);
    CHECK(on.diag.phySnapClkCfg1[1] == 0x20u && on.diag.phyGotClkCfg1[1] == 0x22u);
    CHECK(on.diag.pllSnapOutdiv[1] == 0x00u && on.diag.pllGotOutdiv[1] == 0x05u);
    CHECK(on.diag.pllSnapPerfOpt[1] == 0x01u && on.diag.pllGotPerfOpt[1] == 0x07u);
  }
}

void testStopIntfBeforeCaptureAndNoDs()
{
  // 1. stopIntfsBeforeCold stops INTF1 (master) then INTF2 (slave); saved intfEn restarts both after CTL flush.
  {
    ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why));
    CHECK(savedIntfEn[0] == 1u && savedIntfEn[1] == 1u);
    CHECK(io.intfStopOrder[0] > 0u && io.intfStopOrder[1] > io.intfStopOrder[0]);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 0u && io.regs[slices::intfReg(2u, kIntfEn)] == 0u);
    Snapshot snap;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(snap.intfEn[0] == 0u && snap.intfEn[1] == 0u);
    snap.intfEn[0] = savedIntfEn[0];
    snap.intfEn[1] = savedIntfEn[1];
    CHECK(powerOff(io, cfg, snap).ok);
    io.lastCtlFlushWriteIdx = io.intfEnWriteIdx[0] = io.intfEnWriteIdx[1] = 0u;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 1u && io.regs[slices::intfReg(2u, kIntfEn)] == 1u);
    CHECK(io.intfEnWriteIdx[0] > io.lastCtlFlushWriteIdx && io.intfEnWriteIdx[1] > io.lastCtlFlushWriteIdx);
  }
  // 2. piano-dpu-cold-nods=1 skips DCS 0x4f deep standby while still sending 0x28/0x10 and dropping rails.
  {
    ColdConfig cfg = makeTestCfg();
    cfg.noDeepStandby = true;
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    const Report off = powerOff(io, cfg, snap);
    CHECK(off.ok && !io.vddioState && !io.rscVoteState);
    CHECK(io.dcsLog.size() == 2u && io.dcsLog[0] == 0x28u && io.dcsLog[1] == 0x10u);
  }
  // Partial panel-only snapshots still restore without rebuilding the link.
  {
    ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kPanel, snap, &why));
    io.forceVddioOffFail = true;
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(!off.ok && off.reached == kPanel && off.rollbackAttempted && off.rollbackOk);
    CHECK(!io.linksDownAtReset);
  }
  // Full shutdown failures must restart INTF1/2 even though dpuOn() is skipped.
  {
    ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why));
    Snapshot snap;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    snap.intfEn[0] = savedIntfEn[0];
    snap.intfEn[1] = savedIntfEn[1];
    io.forceVddioOffFail = true;
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(!off.ok && off.reached == kLink && off.rollbackAttempted && off.rollbackOk);
    CHECK(io.linksDownAtReset && io.vddioState);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 1u && io.regs[slices::intfReg(2u, kIntfEn)] == 1u);
  }
  {
    ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why));
    Snapshot snap;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    snap.intfEn[0] = savedIntfEn[0];
    snap.intfEn[1] = savedIntfEn[1];
    io.forceLinkBranchOffFail = true;
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(io.vddioLog.empty() || io.vddioLog.front());
    CHECK(!off.ok && off.reached == kLink && off.rollbackAttempted && off.rollbackOk);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 1u && io.regs[slices::intfReg(2u, kIntfEn)] == 1u);
  }
}

void testO81Lp11AndLongWrite39()
{
  // 1. dcsWriteLong always encodes dtype=0x39 (even for 1-byte 0x11 and 2-byte 0x53 0x24).
  {
    panel::Packet p;
    const uint8_t one[1] = {0x11u};
    CHECK(panel::dcsWriteLong(one, 1u, &p));
    CHECK(p.words[0] == 0xc0390001u && p.words[1] == 0xffffff11u && p.count == 2u && p.bytes == 8u);
    const uint8_t two[2] = {0x53u, 0x24u};
    CHECK(panel::dcsWriteLong(two, 2u, &p));
    CHECK(p.words[0] == 0xc0390002u && p.words[1] == 0xffff2453u && p.count == 2u && p.bytes == 8u);
    uint8_t big[17];
    for (unsigned i = 0; i < 17u; ++i) big[i] = uint8_t(i);
    CHECK(panel::dcsWriteLong(big, 17u, &p));
    CHECK(p.words[0] == 0xc0390011u && p.count == 6u && p.bytes == 24u);
  }
  // 2. LP11 failure before GPIO 2 reset aborts wake cleanly without toggling reset.
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    io.pinLog.clear();
    io.forceLaneNotLp11 = true;
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(!on.ok && on.fallbackToLight);
    CHECK(on.diag.lp11Checked && !on.diag.lp11Ok);
    CHECK(strstr(on.failed, "LP11") != nullptr);
    for (const auto &ev : io.pinLog) CHECK(ev.first != kO81ResetGpio);
  }
}

void testLivenessSelfCheckStallFails()
{
  const ColdConfig cfg = makeTestCfg();
  // Positive: both INTF1/2 advance.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok);
    CHECK(verifyLiveness(io, snap, on, 20u));
    CHECK(on.diag.intfDf[0] > 0u && on.diag.intfDf[1] > 0u);
    char diag[512];
    CHECK(formatDiagSummary(on, diag, sizeof diag) > 0u);
    CHECK(strstr(diag, "i1(df=") != nullptr && strstr(diag, "i2(df=") != nullptr);
    CHECK(strstr(diag, "p0(") != nullptr && strstr(diag, "p1(") != nullptr);
    CHECK(strstr(diag, "lp11=1") != nullptr && strstr(diag, "gpio(") != nullptr);
  }
  // Negative: INTF2 frame counter stalled -> verifyLiveness returns false.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok);
    io.forceStallIntfMask = 0x2u;
    CHECK(!verifyLiveness(io, snap, on, 20u));
    CHECK(on.diag.intfDf[0] > 0u && on.diag.intfDf[1] == 0u);
  }
  // Negative: INTF1 frame counter stalled -> verifyLiveness returns false.
  {
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    CHECK(powerOff(io, cfg, snap).ok);
    Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok);
    io.forceStallIntfMask = 0x1u;
    CHECK(!verifyLiveness(io, snap, on, 40u));
    CHECK(on.diag.intfDf[0] == 0u && on.diag.intfDf[1] > 0u);
  }
  // Worst-case UINT32_MAX diag summary must NOT truncate inside a 1024-byte buffer.
  {
    Report r;
    DiagSnapshot &d = r.diag;
    const uint32_t maxv = 0xffffffffu;
    for (unsigned i = 0; i < 2u; ++i) {
      d.intfDf[i] = d.intfFrame0[i] = d.intfFrame1[i] = d.intfLine[i] = d.intfStatus[i] = d.intfEn[i] = maxv;
      d.dsiStatus0[i] = d.dsiLaneStatus[i] = d.dsiAckErr[i] = d.lanePreReset[i] = maxv;
      d.phySnapClkCfg0[i] = d.phyGotClkCfg0[i] = d.phySnapClkCfg1[i] = d.phyGotClkCfg1[i] = maxv;
      d.phySnapCtrl0[i] = d.phyGotCtrl0[i] = d.phySnapCtrl3[i] = d.phyGotCtrl3[i] = maxv;
      d.phySnapRbuf[i] = d.phyGotRbuf[i] = d.pllSnapOutdiv[i] = d.pllGotOutdiv[i] = maxv;
      d.pllSnapPerfOpt[i] = d.pllGotPerfOpt[i] = d.pllSnapStatusOne[i] = d.pllGotStatusOne[i] = maxv;
    }
    for (unsigned i = 0; i < 3u; ++i) d.pinCfg[i] = d.pinIo[i] = maxv;
    d.lp11Ok = true;
    d.dcs0aAttempted = true;
    d.dcs0aOk = true;
    char diag[1024];
    const size_t n = formatDiagSummary(r, diag, sizeof diag);
    CHECK(n > 0u && n < sizeof diag - 1u);
    CHECK(strstr(diag, "d0a=ok") != nullptr);
  }
}

void testDisplayRscOrdering()
{
  static MockIo *active;
  static unsigned events, trial;
  for (trial = 0; trial < 4; ++trial) {
    ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    active = &io;
    events = 0;
    cfg.rscMode2 = [](bool enter) {
      CHECK(active->rscVoteState);
      CHECK(active->regs[kVbif + kVbifAxiHalt0] & 1);
      if (enter) {
        CHECK(!(active->regs[kDispCc + kCcMdssGdsc] & kGdscCollapse));
        CHECK(active->regs[kDispCc + kCcMdp] & kCbcrEnable);
        CHECK(active->regs[kDispCc + kCcVsync] & kCbcrEnable);
        CHECK(active->regs[kDispCc + kCcAhb] & kCbcrEnable);
        CHECK(active->regs[kGcc + kGccDispHfAxi] & kCbcrEnable);
        CHECK(events == 0);
        ++events;
        return trial != 1;
      }
      CHECK(events == 1);
      ++events;
      return true;
    };
    io.forceVbifHaltTimeout = trial == 2;
    io.forceRscDropFail = trial == 3;
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    const Report off = powerOffWithRollback(io, cfg, snap);
    if (trial == 0) {
      CHECK(off.ok && events == 1 && !io.rscVoteState);
      CHECK(powerOn(io, cfg, snap, kMdssDepth).ok);
    } else {
      CHECK(!off.ok && off.rollbackOk);
    }
    CHECK(events == (trial == 2 ? 0u : 2u));
    CHECK(io.rscVoteState);
  }
}

void testZ47VbifHaltRecoveryAndCleanRollback()
{
  // 1. Slow AXI drain (10 ms > legacy 4 ms, < 20 ms initial window): succeeds without CTL reset.
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    io.vbifHaltDelayUs = 10000u;
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(off.ok);
    CHECK(off.reached == kMdssDepth);
    CHECK(io.ctlSwResetCount == 0u);
    CHECK(off.rscVoteDropped && !io.rscVoteState && !io.vddioState);
  }

  // A wedged port is a refusal to collapse. Resetting the active CTL
  // destroyed scanout on O81 even when the two timing engines restarted.
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    io.vbifStuckUntilCtlReset = true;
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(!off.ok && off.rollbackOk && off.reached == kLink);
    CHECK(!off.rscVoteDropped && io.rscVoteState && io.vddioState);
    CHECK(!io.ctlSwResetCount && io.vbifHaltDeassertCount);
  }

  // 3. Permanent VBIF AXI halt failure: must NOT advance reached to kMdssDepth, must clear
  //    VBIF_AXI_HALT_CTRL0 back to 0 and restore VBIF_CLK_ON, must roll back cleanly from kLink
  //    (never touching GDSC/PLLs/MMCX), preserve active CTLs, and restart INTF1/2!
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why));
    Snapshot snap;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    snap.intfEn[0] = savedIntfEn[0];
    snap.intfEn[1] = savedIntfEn[1];
    io.forceVbifHaltTimeout = true;
    io.lastCtlFlushWriteIdx = io.ctlDspp0FlushWriteIdx = 0u;
    io.intfEnWriteIdx[0] = io.intfEnWriteIdx[1] = 0u;
    io.intfEnRestartCount[0] = io.intfEnRestartCount[1] = 0u;
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(!off.ok);
    CHECK(off.failed && strcmp(off.failed, "VBIF AXI port did not halt") == 0);
    CHECK(io.ctlSwResetCount == 0u);
    CHECK(off.reached == kLink);
    CHECK(io.regs[kVbif + kVbifAxiHalt0] == 0u);
    CHECK(io.regs[kVbif + kVbifClkOn] == snap.vbifClkOn);
    CHECK(off.rollbackAttempted && off.rollbackOk && off.fallbackToLight);
    CHECK(io.rscVoteState && io.vddioState);
    // All CTL0 routing words and layer/ext bindings must survive without rewriting CTL.
    auto snapDpu = [&](uint64_t pa) -> uint32_t {
      for (unsigned k = 0; k < kDpu.n; ++k)
        if (kMdss + kDpu.off[k] == pa) return snap.dpu[k];
      return 0u;
    };
    const uint64_t cb0 = kMdp + kCtlBase;
    for (uint32_t w : kCtlWords) CHECK(io.regs[cb0 + w] == snapDpu(cb0 + w));
    for (unsigned lm = 0; lm < kLmCount; ++lm) {
      CHECK(io.regs[cb0 + kCtlLayerBase + 4u * lm] == snapDpu(cb0 + kCtlLayerBase + 4u * lm));
      CHECK(io.regs[cb0 + kCtlLayerExtBase + 4u * lm] == snapDpu(cb0 + kCtlLayerExtBase + 4u * lm));
      CHECK(io.regs[cb0 + kCtlLayerExt2Base + 4u * lm] == snapDpu(cb0 + kCtlLayerExt2Base + 4u * lm));
      CHECK(io.regs[cb0 + kCtlLayerExt3Base + 4u * lm] == snapDpu(cb0 + kCtlLayerExt3Base + 4u * lm));
      CHECK(io.regs[cb0 + kCtlLayerExt4Base + 4u * lm] == snapDpu(cb0 + kCtlLayerExt4Base + 4u * lm));
    }
    CHECK(!io.ctlDspp0FlushWriteIdx && !io.lastCtlFlushWriteIdx && !io.ctlStartWriteIdx);
    CHECK(io.regs[slices::ctlReg(0u, kCtlFlush)] == 0u);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 1u && io.regs[slices::intfReg(2u, kIntfEn)] == 1u);
    // Single controlled INTF restart inside powerOffWithRollback() (no duplicate restart).
    CHECK(io.intfEnRestartCount[0] == 1u && io.intfEnRestartCount[1] == 1u);
    CHECK(io.intfEnWriteIdx[0] > io.ctlStartWriteIdx && io.intfEnWriteIdx[1] > io.ctlStartWriteIdx);
  }

  // 3b. VBIF halt failure where CTL_FLUSH fails to latch after rollback MUST report rollbackOk=false
  //     and populate compact rollback register diagnostics.
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why));
    Snapshot snap;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    snap.intfEn[0] = savedIntfEn[0];
    snap.intfEn[1] = savedIntfEn[1];
    io.forceVbifHaltTimeout = true;
    io.regs[slices::ctlReg(0u, kCtlFlush)] = 0xa04200c3u;
    io.forceCtlFlushStuck = true;
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(!off.ok && off.rollbackAttempted && !off.rollbackOk);
    CHECK(off.failed && strcmp(off.failed, "CTL did not latch after rollback") == 0);
    CHECK(off.diag.rollbackCtlCaptured && off.diag.rollbackCtlIndex == 0u);
    CHECK(off.diag.rollbackCtlFlush != 0u && off.diag.rollbackTimeoutUs == kCtlRollbackLatchTimeoutUs);
    char diag[512] = {};
    CHECK(formatRollbackDiag(off, diag, sizeof diag) > 0u);
    CHECK(strstr(diag, "ctl=0(") != nullptr && strstr(diag, "vbif(") != nullptr);
  }

  // 4. stopIntfsBeforeCold drains pending CTL_FLUSH before disabling INTF1/2.
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    io.regs[slices::ctlReg(0u, kCtlFlush)] = 0x3u;
    io.ctlFlushDrainPolls = 5u;
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why));
    CHECK(io.ctlFlushDrainPolls == 0u);
    CHECK(io.regs[slices::ctlReg(0u, kCtlFlush)] == 0u);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 0u && io.regs[slices::intfReg(2u, kIntfEn)] == 0u);
  }
}

void testZ53bHotDisplayDrainAndTransientFallback()
{
  // 1. Hot-display drain: stopIntfsBeforeCold() MUST wait for a real VBlank / frame-edge boundary
  //    after CTL_FLUSH clears BEFORE disabling INTF1/2 and BEFORE linkOff()/mdssOff() halts VBIF!
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    io.us = 1000u;
    io.regs[slices::ctlReg(0u, kCtlFlush)] = 0x3u;
    io.ctlFlushDrainPolls = 4u;       // drains in 300 us (at us=1300)
    io.frameAdvanceAfterUs = 9600u;   // simulates ~8.3 ms active 120 Hz frame before VBlank edge
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    bool frameDrained = false;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why, &frameDrained));
    CHECK(frameDrained);
    CHECK(io.ctlFlushDrainPolls == 0u);
    CHECK(io.intf1DisableUs >= 9600u);
    CHECK(io.intfStopOrder[0] > 0u && io.intfStopOrder[1] > io.intfStopOrder[0]);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 0u && io.regs[slices::intfReg(2u, kIntfEn)] == 0u);
    Snapshot snap;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    snap.intfEn[0] = savedIntfEn[0];
    snap.intfEn[1] = savedIntfEn[1];
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(off.ok && off.reached == kMdssDepth && off.rscVoteDropped);
  }

  // 2. Already-idle / stopped INTFs skip the frame-edge drain with 0 wait.
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    io.regs[slices::intfReg(1u, kIntfEn)] = 0u;
    io.regs[slices::intfReg(2u, kIntfEn)] = 0u;
    io.us = 5000u;
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    bool frameDrained = true;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why, &frameDrained));
    CHECK(!frameDrained);
    // Only the final 100 us quiet check elapsed; zero frame-drain stall!
    CHECK(io.us == 5100u);
  }

  // 3. Stalled frame counter during drain is strictly bounded at kColdFrameDrainUs (40 ms) and falls
  //    through non-blockingly without breaking stopIntfsBeforeCold().
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    io.forceStallIntfMask = 0x3u;
    io.us = 0u;
    uint32_t savedIntfEn[2] = {};
    const char *why = nullptr;
    bool frameDrained = true;
    CHECK(stopIntfsBeforeCold(io, savedIntfEn, &why, &frameDrained));
    CHECK(!frameDrained);
    CHECK(io.intf1DisableUs >= kColdFrameDrainUs && io.intf1DisableUs <= kColdFrameDrainUs + 200u);
    CHECK(io.regs[slices::intfReg(1u, kIntfEn)] == 0u && io.regs[slices::intfReg(2u, kIntfEn)] == 0u);
  }

  // 4. ColdFallbackTracker: single cleanly-rolled-back VBIF timeout does NOT permanently kill panel=2;
  //    clean sleep resets consecutive streak; 3 consecutive clean rollbacks degrade safely;
  //    MMCX contention never degrades permanently; fatal/unrecovered error degrades immediately.
  {
    ColdFallbackTracker tr{};
    CHECK(tr.threshold == 3u && !tr.degradedToLight);
    // Transient #1 (clean rollback): stays panel=2 (returns false -> immediate light fallback for this cycle only).
    CHECK(!tr.recordFailure(/*fatal=*/false, /*mmcxBusy=*/false));
    CHECK(tr.consecutiveTransients == 1u && tr.totalFailures == 1u && !tr.degradedToLight);
    // Transient #2 (clean rollback): still stays panel=2.
    CHECK(!tr.recordFailure(/*fatal=*/false, /*mmcxBusy=*/false));
    CHECK(tr.consecutiveTransients == 2u && tr.totalFailures == 2u && !tr.degradedToLight);
    // Shared MMCX busy does NOT advance consecutiveTransients or degrade panel=2.
    CHECK(!tr.recordFailure(/*fatal=*/false, /*mmcxBusy=*/true));
    CHECK(tr.consecutiveTransients == 2u && tr.totalFailures == 3u && !tr.degradedToLight);
    // Successful cold sleep resets consecutiveTransients back to 0!
    tr.recordSuccess();
    CHECK(tr.consecutiveTransients == 0u && !tr.degradedToLight);
    // 3 consecutive clean-rollback transients degrade panel=2 -> 1 safely on the 3rd.
    CHECK(!tr.recordFailure(/*fatal=*/false, /*mmcxBusy=*/false));
    CHECK(!tr.recordFailure(/*fatal=*/false, /*mmcxBusy=*/false));
    CHECK(tr.recordFailure(/*fatal=*/false, /*mmcxBusy=*/false));
    CHECK(tr.consecutiveTransients == 3u && tr.degradedToLight);

    // Fatal / unrecovered error (e.g. rollback failed, wake stall) degrades permanently on the 1st failure!
    ColdFallbackTracker fatalTr{};
    CHECK(fatalTr.recordFailure(/*fatal=*/true, /*mmcxBusy=*/false));
    CHECK(fatalTr.degradedToLight && fatalTr.totalFailures == 1u);
  }
}

void testZ62aBeforeScanoutAndWakeOrdering()
{
  // 1. Bandwidth math for 60/90/120/144 Hz and hz=0 fallback to kDefaultScanoutHz (120 Hz).
  {
    const uint64_t frameBytes = uint64_t(kPanelWidth) * kPanelHeight * 4ull;
    const unsigned rates[] = {60u, 90u, 120u, 144u};
    for (unsigned hz : rates) {
      uint64_t calledAvg = 0, calledPeak = 0;
      const auto r = slices::runBeforeScanout(
          hz, true, [&](uint64_t avg, uint64_t peak, uint32_t *word, uint32_t *addr) -> int32_t {
            calledAvg = avg;
            calledPeak = peak;
            if (word) *word = 0x60123456u;
            if (addr) *addr = 0x30058u;
            return 0;
          });
      CHECK(r.attempted && !r.optedOut && r.settled && !r.deferredDark && r.status == 0);
      CHECK(r.hz == hz && r.avgBps == frameBytes * hz && calledAvg == r.avgBps);
      CHECK(r.peakBps == (r.avgBps * 3ull + 1ull) / 2ull && calledPeak == r.peakBps);
      CHECK(r.word == 0x60123456u && r.addr == 0x30058u);
    }
    const auto def = slices::runBeforeScanout(
        0u, true, [](uint64_t, uint64_t, uint32_t *word, uint32_t *addr) -> int32_t {
          if (word) *word = 0x60000111u;
          if (addr) *addr = 0x30058u;
          return 0;
        });
    CHECK(def.hz == slices::kDefaultScanoutHz && def.avgBps == frameBytes * 120ull && def.settled);
  }

  // 2. Opt-out (muyu-mm0-vote=0), vote failure, and MuyuThermal panelDark deferral (0x40000000).
  {
    bool invoked = false;
    const auto opt = slices::runBeforeScanout(
        120u, false, [&](uint64_t, uint64_t, uint32_t *, uint32_t *) -> int32_t {
          invoked = true;
          return -1;
        });
    CHECK(!invoked && !opt.attempted && opt.optedOut && opt.settled && !opt.deferredDark);

    const auto fail = slices::runBeforeScanout(
        120u, true, [](uint64_t, uint64_t, uint32_t *, uint32_t *) -> int32_t { return -5; });
    CHECK(fail.attempted && !fail.settled && !fail.deferredDark && fail.status == -5);

    const auto dark = slices::runBeforeScanout(
        120u, true, [](uint64_t, uint64_t, uint32_t *word, uint32_t *addr) -> int32_t {
          if (word) *word = slices::kMm0CommitOnlyWord;
          if (addr) *addr = 0x30058u;
          return 0;
        });
    CHECK(dark.attempted && dark.status == 0 && dark.deferredDark && !dark.settled);
    CHECK(dark.word == 0x40000000u && dark.addr == 0x30058u);
  }

  // 3. Cold-wake ordering: runBeforeScanout() votes & settles MM0 strictly BEFORE cold::powerOn()
  //    restarts INTF1/2 via INTF_TIMING_ENGINE_EN.
  {
    const ColdConfig cfg = makeTestCfg();
    MockIo io;
    seedSm8635State(io, cfg);
    Snapshot snap;
    const char *why = nullptr;
    CHECK(capture(io, cfg, kMdssDepth, snap, &why));
    const Report off = powerOffWithRollback(io, cfg, snap);
    CHECK(off.ok && off.reached == kMdssDepth);

    io.intfEnWriteIdx[0] = io.intfEnWriteIdx[1] = 0u;
    uint64_t mm0VoteSeq = 0u;
    const auto bs = slices::runBeforeScanout(
        120u, true, [&](uint64_t, uint64_t, uint32_t *word, uint32_t *addr) -> int32_t {
          mm0VoteSeq = ++io.writeSeq;
          if (word) *word = 0x61230456u;
          if (addr) *addr = 0x30058u;
          return 0;
        });
    CHECK(bs.settled && mm0VoteSeq > 0u);
    const Report on = powerOn(io, cfg, snap, kMdssDepth);
    CHECK(on.ok && !on.snapshotMismatch);
    CHECK(io.intfEnWriteIdx[0] > mm0VoteSeq && io.intfEnWriteIdx[1] > mm0VoteSeq);
  }

  // 4. Light-wake ordering: runBeforeScanout() votes & settles MM0 strictly BEFORE panel::panelOn()
  //    restarts INTF1/2 via INTF_TIMING_ENGINE_EN.
  {
    struct LightWakeIo {
      std::map<uint64_t, uint32_t> regs;
      uint64_t seq = 0u, us = 0u, enUs = 0u, frame = 10u, line = 100u;
      uint64_t mm0VoteSeq = 0u, intfEnWriteSeq[2] = {};
      uint32_t rd(uint64_t pa) {
        if (pa == kGcc + kGccDispAhb || pa == kDispCc + kCcAhb || pa == kDispCc + kCcNonGdscAhb ||
            pa == kDispCc + kCcMdp || pa == kDispCc + kCcPclk0 || pa == kDispCc + kCcPclk1 ||
            pa == kDispCc + kCcByte0 || pa == kDispCc + kCcByte1 || pa == kDispCc + kCcEsc0)
          return 1u;
        if (pa == kDispCc + kCcMdssGdsc) return 0x80000000u;
        if (pa == slices::intfReg(1u, kIntfStatus))
          return (regs[slices::intfReg(1u, kIntfEn)] & 1u) ? slices::kIntfStatusOn : 0u;
        if (pa == slices::intfReg(2u, kIntfStatus))
          return (regs[slices::intfReg(2u, kIntfEn)] & 1u) ? slices::kIntfStatusOn : 0u;
        if (pa == slices::intfReg(1u, kIntfFrameCount) || pa == slices::intfReg(2u, kIntfFrameCount)) {
          const unsigned idx = pa == slices::intfReg(1u, kIntfFrameCount) ? 1u : 2u;
          if (regs[slices::intfReg(idx, kIntfEn)] & 1u) return uint32_t(frame + ((us - enUs) / 8333u));
          return uint32_t(frame);
        }
        if (pa == slices::intfReg(1u, kIntfLineCount) || pa == slices::intfReg(2u, kIntfLineCount)) {
          const unsigned idx = pa == slices::intfReg(1u, kIntfLineCount) ? 1u : 2u;
          if (regs[slices::intfReg(idx, kIntfEn)] & 1u) return uint32_t((line + ((us - enUs) / 4u)) % slices::kVtotal120);
          return uint32_t(line);
        }
        for (unsigned l = 0; l < 2u; ++l) {
          if (pa == kDsi[l] + kDsiIntrCtrl) return regs[pa] | panel::kIntDmaDone;
          if (pa == kDsi[l] + kDsiStatus0) return 0u;
        }
        return regs[pa];
      }
      bool wr(uint64_t pa, uint32_t v, int panelCtl = -1) {
        if (!slices::storeAllowed(pa, v, false, panelCtl)) return false;
        ++seq;
        if (pa == slices::intfReg(1u, kIntfEn) && v == 1u) {
          intfEnWriteSeq[0] = seq;
          if (!enUs) enUs = us;
        }
        if (pa == slices::intfReg(2u, kIntfEn) && v == 1u) {
          intfEnWriteSeq[1] = seq;
          if (!enUs) enUs = us;
        }
        if (pa == slices::ctlReg(0u, kCtlFlush)) {
          regs[pa] = 0u;
          return true;
        }
        if (pa == slices::ctlReg(0u, kCtlSwReset) || pa == kDsi[0] + slices::kDsiSwReset ||
            pa == kDsi[1] + slices::kDsiSwReset) {
          regs[pa] = 0u;
          return true;
        }
        regs[pa] = v;
        return true;
      }
      void delayUs(uint32_t d) { us += d; }
      void sleepMs(uint32_t ms) { us += uint64_t(ms) * 1000u; }
      uint64_t nowUs() { return us; }
      uint64_t pollDeadline(uint32_t d) { return us + d; }
      void pollWait(uint64_t deadline, bool) {
        if (deadline > us) us = deadline;
      }
      uintptr_t irqOff() { return 0; }
      void irqRestore(uintptr_t) {}
    } lio;
    lio.regs[slices::ctlReg(0u, kCtlIntfActive)] = slices::kIntfFlushDsi;
    lio.regs[slices::ctlReg(0u, kCtlIntfMaster)] = slices::kDsiIntfMaster;
    lio.regs[slices::ctlReg(0u, kCtlTop)] = 0u;
    lio.regs[slices::ctlReg(0u, kCtlLayerBase)] = 0x0100002du;
    lio.regs[slices::intfReg(1u, kIntfEn)] = 0u;
    lio.regs[slices::intfReg(2u, kIntfEn)] = 0u;
    lio.regs[slices::intfReg(1u, kIntfHsyncCtl)] = (kBoardLinkHtotal120 << 16) | 16u;
    lio.regs[slices::intfReg(2u, kIntfHsyncCtl)] = (kBoardLinkHtotal120 << 16) | 16u;
    lio.regs[slices::intfReg(1u, kIntfVsyncPeriod)] = kBoardLinkHtotal120 * kBoardVtotal120;
    lio.regs[slices::intfReg(2u, kIntfVsyncPeriod)] = kBoardLinkHtotal120 * kBoardVtotal120;
    for (unsigned l = 0; l < 2u; ++l) {
      lio.regs[kDsi[l] + kDsiCtrl] = panel::kCtrlEnable | panel::kCtrlVideo;
      lio.regs[kDsi[l] + kDsiTotal] = ((kBoardVtotal120 - 1u) << 16) | (kBoardLinkHtotal120 - 1u);
      lio.regs[kDsi[l] + panel::kDsiTrigCtrl] = panel::kTrigDmaSw;
      lio.regs[kDsi[l] + kDsiClkCtrl] = 0u;
    }
    slices::LivePath path;
    path.ok = true;
    path.ctl = 0;
    path.intfActive = slices::kIntfFlushDsi;
    path.intfMaster = slices::kDsiIntfMaster;
    path.link[0].dsiCtrl = path.link[1].dsiCtrl = panel::kCtrlEnable | panel::kCtrlVideo;
    path.link[0].vtotal = path.link[1].vtotal = kBoardVtotal120;
    panel::Options opts;
    opts.engines = true;
    opts.sleepOutMs = 1u;
    opts.displayOnMs = 1u;
    panel::Fetch fetch{};
    const auto bs = slices::runBeforeScanout(
        120u, true, [&](uint64_t, uint64_t, uint32_t *word, uint32_t *addr) -> int32_t {
          lio.mm0VoteSeq = ++lio.seq;
          if (word) *word = 0x61230456u;
          if (addr) *addr = 0x30058u;
          return 0;
        });
    CHECK(bs.settled && lio.mm0VoteSeq > 0u);
    const panel::Result wake = panel::panelOn(lio, path, opts, true, fetch);
    CHECK(wake.ok && wake.scanoutRestored);
    CHECK(lio.intfEnWriteSeq[0] > lio.mm0VoteSeq && lio.intfEnWriteSeq[1] > lio.mm0VoteSeq);
  }

  // 6. Source regression guard: DpuSlices.cpp wires beforeScanout() before BOTH wake entry points,
  //    raises MM0 before mode-switch timing changes, and carries the SM8635 verification note.
  {
    std::ifstream in("drivers/soc/display/PianoDpu/DpuSlices.cpp");
    CHECK(in.good());
    std::ostringstream ss;
    ss << in.rdbuf();
    const std::string src = ss.str();
    const size_t coldBs = src.find("beforeScanout(\"cold-wake\")");
    const size_t coldOn = src.find("cold::powerOn(");
    const size_t lightBs = src.find("beforeScanout(\"light-wake\")");
    const size_t lightOn = src.find("panel::panelOn(");
    const size_t modePre = src.find("if (hz > prevHz && hz != modes::kHighModeHz)");
    const size_t modeCall = src.find("modes::switchTo(");
    CHECK(coldBs != std::string::npos && coldOn != std::string::npos && coldBs < coldOn);
    CHECK(lightBs != std::string::npos && lightOn != std::string::npos && lightBs < lightOn);
    CHECK(modePre != std::string::npos && modeCall != std::string::npos && modePre < modeCall);
    CHECK(src.find("待对照 muyu 实时 FDT/厂商模块核实") != std::string::npos);
  }
}

}  // namespace

int main()
{
  testZeroSm8750ConstantsInSources();
  testSm8635AndO81Constants();
  testO81TablesAndDtsProvenance();
  testTwoLevelPanelSleepArgsAndGates();
  testFullColdOffOnAndSnapshotVerify();
  testLiveWinZ23DispccRoundTrip();
  testSnapshotMismatchAndRollback();
  testDsiRdbkDataCtrlExcluded();
  testDsi1SlaveProgramAndPhyVerify();
  testStopIntfBeforeCaptureAndNoDs();
  testO81Lp11AndLongWrite39();
  testLivenessSelfCheckStallFails();
  testDisplayRscOrdering();
  testZ47VbifHaltRecoveryAndCleanRollback();
  testZ53bHotDisplayDrainAndTransientFallback();
  testZ62aBeforeScanoutAndWakeOrdering();
  if (gFailures) {
    fprintf(stderr, "FAILED: %d check(s)\n", gFailures);
    return 1;
  }
  printf("DpuCold SM8635 + CSOT O81 host unit tests: ALL PASSED\n");
  return 0;
}
