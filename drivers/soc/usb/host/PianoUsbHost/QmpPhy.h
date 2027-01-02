// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "UsbHostSurvey.h"
#include "MuyuQmpTable.h"

namespace pianousbhost {
// gcc-cliffs reset IDs 20 and 22, gcc_parent_map_12. dwc3-msm-core EXTRA_INP_REG.
constexpr uint32_t kPipeMux = 0x3906c, kComboReset = 0x50008, kUsbReset = 0x50000;
constexpr uint32_t kExtraInput = 0x1e4, kSsDisable = 1u << 5;
// Retry once on UTMI if PCS locks but no root port responds. Any CCS
// (including a working USB2 companion) ends the trial without a disconnect.
struct SsTrial {
  uint64_t until = 0;
  void start(uint64_t now, bool ss) { until = ss ? now + 3000 : 0; }
  bool expired(uint64_t now, bool connected) {
    if (connected) until = 0;
    if (!until || now < until) return false;
    until = 0;
    return true;
  }
};

template<class H> bool replayHostGlue(H &h)
{
  using namespace pianohw;
  if (!h.glueClocked() || prtcap(h.rd(kDwc3 + kGctl)) != kPrtcapHost ||
      (h.rd(kDwc3 + kGsts) & kGstsCurmodMask) != 1) return false;
  auto clear = [&](uint32_t off, uint32_t mask) {
    if (!h.glueClocked()) return false;
    const auto before = h.rd(kQscratch + off);
    if (before == ~0u || !h.glueClocked()) return false;
    h.wr(kQscratch + off, before & ~mask);
    return h.glueClocked() && !(h.rd(kQscratch + off) & mask);
  };
  if (!clear(kQsSsPhyCtrl, kQsLane0PwrPresent) || !clear(kQsHsPhyCtrl, kQsUtmiOtgVbusValid | kQsSwSessvldSel))
    return false;
  const uint32_t g1 = h.rd(kDwc3 + kGuctl1);
  constexpr uint32_t wantG1 = kGuctl1ResumeOpmodeHsHost | kGuctl1ParkmodeDisable;
  if (g1 != ~0u && (g1 & wantG1) != wantG1) h.wr(kDwc3 + kGuctl1, g1 | wantG1);
  const uint32_t ip = h.rd(kDwc3 + kGsnpsid) >> 16;
  if (ip == kIpDwc31 || ip == kIpDwc32) {
    const uint32_t rx = h.rd(kDwc3 + kGrxThrCfg);
    if (rx != ~0u && (rx & kGrxThrCfgPktCntSel)) h.wr(kDwc3 + kGrxThrCfg, rx & ~kGrxThrCfgPktCntSel);
  }
  return true;
}

enum class Training { usb2, usb3, unsafe };

struct QmpDiag {
  const char *stage = "ok";
  uint32_t phyMode = 0;
  uint32_t typec = 0;
  uint32_t pcsStatus1 = 0;
  uint32_t pipeMux = 0;
  uint32_t usb3Pipe = 0;
};

template<class H> bool masked(H &h, uint64_t reg, uint32_t mask, uint32_t value)
{
  const uint32_t old = h.rd(reg);
  if (old == ~0u) return false;
  h.wr(reg, (old & ~mask) | (value & mask));
  const auto actual = h.rd(reg);
  return actual != ~0u && !((actual ^ value) & mask);
}

template<class H> bool pipeSelect(H &h, bool ss)
{
  using namespace pianohw;
  auto qs = [&](uint32_t off, uint32_t mask, uint32_t bits) {
    if (!h.glueClocked()) return false;
    const uint32_t before = h.rd(kQscratch + off);
    if (before == ~0u || !h.glueClocked()) return false;
    h.wr(kQscratch + off, (before & ~mask) | bits);
    if (!h.glueClocked()) return false;
    const auto after = h.rd(kQscratch + off);
    return after != ~0u && (after & mask) == bits;
  };
  constexpr auto selects = kQsPipeUtmiClkSel | kQsPipe3PhystatusSw;
  if (!qs(kQsGeneralCfg, kQsPipeUtmiClkDis, kQsPipeUtmiClkDis)) return false;
  h.delayUs(100);
  if (!qs(kQsGeneralCfg, selects, ss ? 0 : selects)) return false;
  h.delayUs(100);
  return qs(kQsGeneralCfg, kQsPipeUtmiClkDis, 0) && qs(kExtraInput, kSsDisable, ss ? 0 : kSsDisable);
}

template<class H> bool phyAccessible(H &h)
{
  using namespace pianohw;
  return h.glueClocked() && gdscOn(h.rd(kGcc + kGccUsb3PhyGdsc)) &&
         branchOn(h.rd(kGcc + kGccUsb3PhyAux)) && branchOn(h.rd(kGcc + kGccUsb3PhyComAux));
}

// Only called with the owner stopped. Never reset an active DP route.
template<class H> bool qmpDown(H &h, bool preserveDp = false)
{
  using namespace pianohw;
  // A dock can enter DP while a USB loan is running. Only disconnect
  // the controller from PIPE in that case, never reset the shared block.
  if (preserveDp) return pipeSelect(h, false);
  if (!phyAccessible(h)) return false;
  const auto mode = h.rd(kQmp + kDpComPhyMode);
  if (mode == ~0u) return false;
  if (mode & kPhyModeDp) return pipeSelect(h, false);
  return pipeSelect(h, false) && masked(h, kGcc + kPipeMux, 3, 2) &&
         masked(h, kGcc + kGccUsb3PhyPipe, 1, 0) &&
         phyAccessible(h) && masked(h, kQmp + kPcs + kPcsSwReset, 1, 1) &&
         phyAccessible(h) && masked(h, kQmp + kPcs + kPcsStart, 3, 0) &&
         phyAccessible(h) && masked(h, kQmp + kPcs + kPcsPowerDown, 1, 0);
}

template<class H> Training qmpUp(H &h, unsigned cc, bool preserveDp = false, QmpDiag *diag = nullptr)
{
  using namespace pianohw;
  auto failStage = [&](const char *stage, Training ret) {
    if (diag) {
      diag->stage = stage;
      if (phyAccessible(h)) {
        diag->phyMode = h.rd(kQmp + kDpComPhyMode);
        diag->typec = h.rd(kQmp + kDpComTypec);
        diag->pcsStatus1 = h.rd(kQmp + kPcs + kPcsStatus1);
      }
      if (h.glueClocked()) {
        diag->pipeMux = h.rd(kGcc + kPipeMux);
        diag->usb3Pipe = h.rd(kGcc + kGccUsb3PhyPipe);
      }
    }
    return ret;
  };
  if (!h.glueClocked()) return failStage("glue-unclocked", Training::unsafe);
  const auto utmi = [&](const char *why) {
    return pipeSelect(h, false) ? failStage(why, Training::usb2) : failStage("pipe-select-utmi", Training::unsafe);
  };
  if (preserveDp) return utmi("preserve-dp");
  if (cc != 1 && cc != 2) return utmi("invalid-cc");
  if (!gdscOn(h.rd(kGcc + kGccUsb3PhyGdsc))) return utmi("phy-gdsc-off");
  if (!masked(h, kTcsrUsb3ClkRef, 1, 1) || !masked(h, kGcc + kGccUsb3PhyAux, 1, 1) ||
      !masked(h, kGcc + kGccUsb3PhyComAux, 1, 1)) return utmi("phy-aux-clk");
  h.delayUs(50);
  if (!phyAccessible(h)) return utmi("phy-inaccessible");
  if (h.rd(kQmp + kDpComPhyMode) & kPhyModeDp) return utmi("dp-active");
  if (!qmpDown(h) || !phyAccessible(h)) return failStage("pre-qmp-down", Training::unsafe);
  if (h.rd(kQmp + kDpComPhyMode) & kPhyModeDp) return utmi("dp-active-post-down");
  // stock resets <0x14 0x16>, phy-msm-ssusb-qmp: global encloses USB.
  if (!masked(h, kGcc + kComboReset, 1, 1)) return failStage("combo-reset-assert", Training::unsafe);
  const bool asserted = masked(h, kGcc + kUsbReset, 1, 1);
  h.delayUs(20);
  const bool released = masked(h, kGcc + kUsbReset, 1, 0);
  if (!masked(h, kGcc + kComboReset, 1, 0) || !asserted || !released) return failStage("reset-release", Training::unsafe);
  h.delayUs(20);
  auto update = [&](uint32_t off, uint32_t mask, uint32_t value) {
    return phyAccessible(h) && masked(h, kQmp + off, mask, value);
  };
  if (!update(kDpComPowerDown, 1, 1) || !update(kDpComResetOvrd, 15, 15) ||
      !update(kDpComTypec, 3 | kTypecInvertCc, kTypecPortSelectMux | (cc - 1)) ||
      !update(kDpComPhyMode, 3, kPhyModeUsb3) || !update(kDpComResetOvrd, 12, 0) ||
      !update(kDpComSwi, 3, 0) || !update(kDpComSwReset, 1, 0) ||
      !update(kPcs + kPcsPowerDown, 1, 1)) return failStage("com-init", Training::unsafe);
  for (auto w : muyuQmpInit) {
    if (!phyAccessible(h)) return failStage("table-write", Training::unsafe);
    h.wr(kQmp + w.offset, w.value);
  }
  h.delayUs(20);
  if (!update(kPcs + kPcsSwReset, 1, 0) || !update(kPcs + kPcsStart, 3, 3)) return failStage("pcs-start", Training::unsafe);
  const char *lockFail = "pcs-lock-timeout";
  for (unsigned i = 0; i < 500; ++i) {
    if (!phyAccessible(h)) return failStage("pcs-poll-inaccessible", Training::unsafe);
    if (!(h.rd(kQmp + kPcs + kPcsStatus1) & kPcsPhyStatus)) {
      if (!masked(h, kGcc + kPipeMux, 3, 0) || !masked(h, kGcc + kGccUsb3PhyPipe, 1, 1)) {
        lockFail = "pipe-clk-enable";
        break;
      }
      h.delayUs(100);
      if (branchOn(h.rd(kGcc + kGccUsb3PhyPipe)) && pipeSelect(h, true)) {
        return failStage("ok", Training::usb3);
      }
      lockFail = "pipe-select-ss";
      break;
    }
    h.delayUs(100);
  }
  return qmpDown(h) ? failStage(lockFail, Training::usb2) : failStage("post-fail-qmp-down", Training::unsafe);
}
} // namespace pianousbhost
