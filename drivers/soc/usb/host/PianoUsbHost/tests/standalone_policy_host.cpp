// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for StandalonePolicy.h and SM8635 standalone hostSwitch/backToDevice behavior.
#include "StandalonePolicy.h"
#include "XhciHost.h"
#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace pianousbhost;
using namespace pianohw;

static int failures;
#define CHECK(c)                                                        \
  do {                                                                  \
    if (!(c)) {                                                         \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);          \
      ++failures;                                                       \
    }                                                                   \
  } while (0)

namespace {

struct MuyuDwc3Model {
  uint32_t gsnpsid = 0x33313130u;   // DWC_usb31
  uint32_t gversion = 0x3139302au;  // 1.90a (observed live on muyu)
  uint32_t gctl = 0x00102001u;      // PRTCAPDIR=2 (device)
  uint32_t gsts = 0x7e800000u;      // CURMOD=0 (device)
  uint32_t guctl = 0x0d014802u;
  uint32_t guctl1 = 0x00000000u;
  uint32_t grxthrcfg = 0x04f30000u;
  uint32_t gusb2 = 0x00102400u;
  uint32_t gusb3 = 0x0b081402u;
  uint32_t gevntsiz = 0x00001000u;
  uint32_t dctl = 0x10f00000u;      // RUN_STOP=0
  uint32_t dsts = 0x00d23b74u;      // DEVCTRLHLT=1
  uint32_t qsGeneral = 0x00000004u;
  uint32_t qsHs = 0x00000000u;
  uint32_t qsSs = 0x00000000u;
  int csftrstPolls = 0;
  std::vector<std::pair<uint64_t, uint32_t>> stores;

  uint32_t rd(uint64_t pa)
  {
    switch (pa) {
      case kDwc3 + kGsnpsid: return gsnpsid;
      case kDwc3 + kGversion: return gversion;
      case kDwc3 + kGctl: return gctl;
      case kDwc3 + kGsts:
        return (gsts & ~kGstsCurmodMask) | (prtcap(gctl) == kPrtcapHost ? 1u : 0u);
      case kDwc3 + kGuctl: return guctl;
      case kDwc3 + kGuctl1: return guctl1;
      case kDwc3 + kGrxThrCfg: return grxthrcfg;
      case kDwc3 + kGusb2PhyCfg: return gusb2;
      case kDwc3 + kGusb3PipeCtl: return gusb3;
      case kDwc3 + kGevntSiz: return gevntsiz;
      case kDwc3 + kDctl:
        if ((dctl & kDctlCsftrst) && ++csftrstPolls >= 2) dctl &= ~kDctlCsftrst;
        return dctl;
      case kDwc3 + kDsts: return dsts;
      case kQscratch + kQsGeneralCfg: return qsGeneral;
      case kQscratch + kQsHsPhyCtrl: return qsHs;
      case kQscratch + kQsSsPhyCtrl: return qsSs;
      default: return 0;
    }
  }

  void wr(uint64_t pa, uint32_t v)
  {
    stores.emplace_back(pa, v);
    switch (pa) {
      case kDwc3 + kGctl: gctl = v; break;
      case kDwc3 + kGuctl: guctl = v; break;
      case kDwc3 + kGuctl1: guctl1 = v; break;
      case kDwc3 + kGrxThrCfg: grxthrcfg = v; break;
      case kDwc3 + kGusb2PhyCfg: gusb2 = v; break;
      case kDwc3 + kGusb3PipeCtl: gusb3 = v; break;
      case kDwc3 + kGevntSiz: gevntsiz = v; break;
      case kDwc3 + kDctl:
        dctl = v;
        if (v & kDctlCsftrst) csftrstPolls = 0;
        break;
      case kQscratch + kQsGeneralCfg: qsGeneral = v; break;
      case kQscratch + kQsHsPhyCtrl: qsHs = v; break;
      case kQscratch + kQsSsPhyCtrl: qsSs = v; break;
      default: break;
    }
  }

  void delayUs(uint32_t) {}
  void sleepMs(uint32_t) {}
  bool glueClocked() { return true; }
  uint32_t memRd(uint32_t) { return 0; }
  void memWr(uint32_t, uint32_t) {}
  void memBarrier() {}
  uint64_t dmaBus() const { return 0; }
};

}  // namespace

int main()
{
  // 1. Standalone policy defaults
  CHECK(!standalone::useCoherentDma(0));
  CHECK(!standalone::useCoherentDma(1));
  CHECK(standalone::useCoherentDma(2));

  CHECK(!standalone::defaultUtmiAsPipe(true));
  CHECK(standalone::defaultUtmiAsPipe(false));

  CHECK(standalone::defaultHostLevel(true) == 6u);
  CHECK(standalone::defaultHostLevel(false) == 0u);

  CHECK(standalone::defaultHostDelay(true, 1) == 0);
  CHECK(standalone::defaultHostDelay(true, 4) == 0);
  CHECK(standalone::defaultHostDelay(true, 5) == 5);
  CHECK(standalone::defaultHostDelay(true, 6) == 5);
  CHECK(standalone::defaultHostDelay(false, 6) == 0);
  CHECK(standalone::defaultHostProbe(true, 5));
  CHECK(!standalone::defaultHostProbe(true, 6));
  CHECK(standalone::defaultHostProbe(false, 6));
  CHECK(standalone::defaultUseA2(true));
  CHECK(!standalone::defaultUseA2(false));
  CHECK(standalone::defaultQmpMux(true));
  CHECK(!standalone::defaultQmpMux(false));
  CHECK(!standalone::defaultIr12Poll(true));
  CHECK(!standalone::defaultIr12Poll(false));
  CHECK(!standalone::defaultHostDrp(true));
  CHECK(!standalone::defaultHostDrp(false));
  CHECK(standalone::repeaterForceByte(0x00u, true) == 0x40u);
  CHECK(standalone::repeaterForceByte(0x40u, false) == 0x00u);
  CHECK(standalone::repeaterForceByte(0xa5u, true) == 0xe5u);
  CHECK(standalone::repeaterForceByte(0xe5u, false) == 0xa5u);
  CHECK(standalone::kHostDrpMode == 0x00);

  // Continuous standalone lifecycle policy
  for (uint32_t lvl = 1; lvl <= 5; ++lvl) {
    CHECK(!standalone::isContinuousStandalone(true, lvl, 0));
    CHECK(!standalone::isContinuousStandalone(true, lvl, 30));
  }
  CHECK(standalone::isContinuousStandalone(true, 6, 0));
  CHECK(!standalone::isContinuousStandalone(true, 6, 1));
  CHECK(!standalone::isContinuousStandalone(true, 6, 60));
  CHECK(!standalone::isContinuousStandalone(false, 6, 0));

  CHECK(standalone::hostSwitchAllowed(true, 0, 12345));
  CHECK(!standalone::hostSwitchAllowed(false, 0, 12345));
  CHECK(standalone::hostSwitchAllowed(false, 20000, 12345));
  CHECK(!standalone::hostSwitchAllowed(false, 12345, 12345));

  CHECK(standalone::sessionContinue(true, false, 0, 999999));
  CHECK(!standalone::sessionContinue(true, true, 0, 999999));
  CHECK(standalone::sessionContinue(false, false, 5000, 4999));
  CHECK(!standalone::sessionContinue(false, false, 5000, 5000));
  CHECK(!standalone::sessionContinue(false, true, 5000, 1000));

  // QMP DP_COM_TYPEC_CTRL orientation mux planner
  CHECK(!standalone::planQmpOrientationMux(false, true, 0x03030303u, true, 1).shouldWrite);
  CHECK(!standalone::planQmpOrientationMux(true, false, 0x03030303u, true, 1).shouldWrite);
  CHECK(!standalone::planQmpOrientationMux(true, true, 0x03030303u, false, 1).shouldWrite);
  CHECK(!standalone::planQmpOrientationMux(true, true, 0x03030303u, true, 0).shouldWrite);
  CHECK(!standalone::planQmpOrientationMux(true, true, 0x03030303u, true, 3).shouldWrite);
  // Already CC2 reverse (0x03030303) -> no store needed
  CHECK(!standalone::planQmpOrientationMux(true, true, 0x03030303u, true, 2).shouldWrite);
  // Boot word 0x03030303 with CC1 normal -> clear bit 0, keep bit 1
  {
    const auto p = standalone::planQmpOrientationMux(true, true, 0x03030303u, true, 1);
    CHECK(p.shouldWrite);
    CHECK(p.targetOrientation == 1);
    CHECK(p.nextWord == 0x02u);
  }
  // Word 0x02020202 (CC1 normal) with CC2 reverse -> set bit 0, keep bit 1
  {
    const auto p = standalone::planQmpOrientationMux(true, true, 0x02020202u, true, 2);
    CHECK(p.shouldWrite);
    CHECK(p.targetOrientation == 2);
    CHECK(p.nextWord == 0x03u);
  }
  // Hardware-select word with kTypecInvertCc (0x04) preserved across CC1 / CC2 muxing
  {
    const auto p1 = standalone::planQmpOrientationMux(true, true, 0x04040404u, true, 1);
    CHECK(p1.shouldWrite && p1.nextWord == 0x06u);
    const auto p2 = standalone::planQmpOrientationMux(true, true, 0x04040404u, true, 2);
    CHECK(p2.shouldWrite && p2.nextWord == 0x07u);
  }

  // Type-C hot-plug transition tracker (Mac Rp -> detach -> USB device Rd -> detach -> powered hub Rd+Ra)
  {
    standalone::PortTracker tr;
    TypecView mac;
    mac.attached = true;
    mac.sourceMode = false;
    mac.vbus = true;
    mac.cc = 2;
    mac.partner = Partner::source;
    CHECK(tr.update(mac, kModeSinkOnly, 0x00, 0x18) == standalone::PortEvent::initial);
    CHECK(tr.transitions == 0 && tr.hostAttaches == 0);
    CHECK(tr.update(mac, kModeSinkOnly, 0x00, 0x18) == standalone::PortEvent::none);

    TypecView detached;
    CHECK(tr.update(detached, standalone::kHostDrpMode, 0x00, 0x18) == standalone::PortEvent::detached);
    CHECK(tr.transitions == 1 && tr.hostAttaches == 0);

    TypecView udisk;
    udisk.attached = true;
    udisk.sourceMode = true;
    udisk.vbus = true;
    udisk.cc = 1;
    udisk.partner = Partner::usbDevice;
    CHECK(tr.update(udisk, standalone::kHostDrpMode, 0x00, 0x18) == standalone::PortEvent::attachedHostDevice);
    CHECK(tr.transitions == 2 && tr.hostAttaches == 1);
    CHECK(tr.update(udisk, standalone::kHostDrpMode, 0x00, 0x18) == standalone::PortEvent::none);

    CHECK(tr.update(detached, standalone::kHostDrpMode, 0x00, 0x18) == standalone::PortEvent::detached);
    CHECK(tr.transitions == 3 && tr.hostAttaches == 1);

    TypecView hub;
    hub.attached = true;
    hub.sourceMode = true;
    hub.vbus = true;
    hub.cc = 2;
    hub.partner = Partner::poweredCableDevice;
    CHECK(tr.update(hub, standalone::kHostDrpMode, 0x01, 0x18) == standalone::PortEvent::attachedHostDevice);
    CHECK(tr.transitions == 4 && tr.hostAttaches == 2);
  }

  // 2. TYPE_C_MODE_CFG save/restore state machine
  standalone::ModeRestore mr;
  uint8_t out = 0xff;
  CHECK(!standalone::takeRestore(mr, out));
  standalone::beginSave(mr, false, 0x02);
  CHECK(!mr.saved);
  standalone::beginSave(mr, true, 0x02);
  CHECK(mr.saved && mr.value == 0x02);
  // Second save before restore must keep the original value
  standalone::beginSave(mr, true, 0x00);
  CHECK(mr.saved && mr.value == 0x02);
  CHECK(standalone::takeRestore(mr, out));
  CHECK(out == 0x02 && !mr.saved);
  CHECK(!standalone::takeRestore(mr, out));

  // 3. hostSwitch + backToDevice on muyu live state with utmiAsPipe = false
  MuyuDwc3Model m;
  HostPolicy p;
  p.coreSoftReset = 2;
  p.utmiAsPipe = standalone::defaultUtmiAsPipe(true);

  const SwitchResult sw = hostSwitch(m, p);
  CHECK(sw.ok);
  CHECK(sw.glueStores == 0);
  CHECK(!sw.utmiSelected);
  CHECK(!sw.overrideCleared);
  CHECK(sw.csftrst);
  CHECK(!sw.gctlReset);
  CHECK(prtcap(sw.now.gctl) == kPrtcapHost);
  CHECK((sw.now.gsts & kGstsCurmodMask) == 1u);
  CHECK(!(m.guctl & kGuctlHstInAutoRetry));
  CHECK((m.guctl1 & (kGuctl1ResumeOpmodeHsHost | kGuctl1ParkmodeDisable)) ==
        (kGuctl1ResumeOpmodeHsHost | kGuctl1ParkmodeDisable));
  CHECK(sw.rxThrCleared && m.grxthrcfg == 0x00f30000u);
  CHECK(m.qsGeneral == 0x00000004u);
  for (const auto &s : m.stores) {
    CHECK(s.first != kQscratch + kQsGeneralCfg);
    CHECK(s.first != kQscratch + kQsHsPhyCtrl);
    CHECK(s.first != kQscratch + kQsSsPhyCtrl);
  }

  const BackResult b = backToDevice(m, sw, p);
  CHECK(b.ok);
  CHECK(b.glueStores == 0);
  CHECK(prtcap(b.now.gctl) == kPrtcapDevice);
  CHECK(m.grxthrcfg == 0x04f30000u);
  CHECK(m.guctl == 0x0d014802u);
  CHECK(m.guctl1 == 0x00000000u);
  CHECK(m.qsGeneral == 0x00000004u);

  // 4. Standalone ADSP mode & multi-witness orientation resolution
  for (uint32_t lvl = 1; lvl <= 5; ++lvl) CHECK(standalone::defaultAdspMode(true, lvl) == 0);
  CHECK(standalone::defaultAdspMode(true, 6) == 2);
  CHECK(standalone::defaultAdspMode(false, 6) == 0);

  CHECK(!standalone::shouldRunAdspSurvey(false, 1));
  CHECK(!standalone::shouldRunAdspSurvey(true, 0));
  CHECK(standalone::shouldRunAdspSurvey(true, 1));
  CHECK(!standalone::shouldRunAdspSurvey(true, 2));

  CHECK(!standalone::shouldStartAdspGlink(false, 2));
  CHECK(!standalone::shouldStartAdspGlink(true, 0));
  CHECK(!standalone::shouldStartAdspGlink(true, 1));
  CHECK(standalone::shouldStartAdspGlink(true, 2));

  // Orientation priority: UCSI (when connected & 1/2) -> PAN (1/2) -> PMIC (when attached & 1/2) -> 0
  CHECK(standalone::resolveStandaloneOrientation(true, 2, 1, true, 1) == 2);
  CHECK(standalone::resolveStandaloneOrientation(true, 1, 2, true, 2) == 1);
  CHECK(standalone::resolveStandaloneOrientation(true, 0, 2, true, 1) == 2);   // UCSI 1.x (-1 -> 0) falls back to PAN
  CHECK(standalone::resolveStandaloneOrientation(false, 2, 1, true, 2) == 1);  // Disconnected UCSI falls back to PAN
  CHECK(standalone::resolveStandaloneOrientation(false, 0, 0, true, 2) == 2);  // PMIC fallback
  CHECK(standalone::resolveStandaloneOrientation(false, 0, 0, false, 2) == 0); // Detached PMIC ignored
  CHECK(standalone::resolveStandaloneOrientation(true, 3, 9, true, 0) == 0);

  // 5. DWC3 pre-SMMU quiesce (device mode + host mode + failure gates)
  {
    struct QuiesceModel {
      uint32_t gctl = 0x00102001u, gsts = 0x7e800000u;
      uint32_t dctl = kDctlRunStop | (5u << 5), dsts = 0;
      uint32_t capLen = 0x20u, usbcmd = kUsbCmdRun | kUsbCmdInte, usbsts = 0;
      int pollsLeft = 2;
      std::vector<std::pair<uint64_t, uint32_t>> writes;
      uint32_t rd(uint64_t pa)
      {
        if (pa == kXhci + kGctl) return gctl;
        if (pa == kXhci + kGsts) return gsts;
        if (pa == kXhci + kDctl) return dctl;
        if (pa == kXhci + kDsts) {
          if (!(dctl & kDctlRunStop) && pollsLeft > 0 && --pollsLeft == 0) dsts |= kDstsDevCtrlHlt;
          return dsts;
        }
        if (pa == kXhci + kCapLength) return capLen;
        if (pa == kXhci + 0x20u + kOpUsbCmd) return usbcmd;
        if (pa == kXhci + 0x20u + kOpUsbSts) {
          if (!(usbcmd & kUsbCmdRun) && pollsLeft > 0 && --pollsLeft == 0) usbsts |= kUsbStsHalted;
          return usbsts;
        }
        return 0;
      }
      void wr(uint64_t pa, uint32_t v)
      {
        writes.emplace_back(pa, v);
        if (pa == kXhci + kDctl) dctl = v;
        if (pa == kXhci + 0x20u + kOpUsbCmd) usbcmd = v;
      }
    };
    const char *why = nullptr;
    // Device running -> clears RUN_STOP | ULSTCHNGREQ, waits DEVCTRLHLT
    {
      QuiesceModel qm;
      CHECK(standalone::quiesceDwc3ForSmmu([&](uint64_t pa) { return qm.rd(pa); },
                                           [&](uint64_t pa, uint32_t v) { qm.wr(pa, v); },
                                           [](uint32_t) {}, &why));
      CHECK((qm.dctl & (kDctlRunStop | kDctlUlstChngReqMask)) == 0);
      CHECK((qm.dsts & kDstsDevCtrlHlt) != 0);
    }
    // Device halt timeout -> fails cleanly
    {
      QuiesceModel qm;
      qm.pollsLeft = -1;
      CHECK(!standalone::quiesceDwc3ForSmmu([&](uint64_t pa) { return qm.rd(pa); },
                                            [&](uint64_t pa, uint32_t v) { qm.wr(pa, v); },
                                            [](uint32_t) {}, &why));
      CHECK(why && std::string(why) == "device halt failed");
    }
    // Host running -> clears USBCMD.RS, waits USBSTS.HCH
    {
      QuiesceModel qm;
      qm.gctl = 0x00101001u;
      qm.gsts = 0x7e800001u;
      CHECK(standalone::quiesceDwc3ForSmmu([&](uint64_t pa) { return qm.rd(pa); },
                                           [&](uint64_t pa, uint32_t v) { qm.wr(pa, v); },
                                           [](uint32_t) {}, &why));
      CHECK((qm.usbcmd & kUsbCmdRun) == 0);
      CHECK((qm.usbsts & kUsbStsHalted) != 0);
      CHECK(qm.writes.size() == 1 && qm.writes[0].first == kXhci + 0x20u + kOpUsbCmd);
    }
    // Host already halted -> zero writes to USBCMD
    {
      QuiesceModel qm;
      qm.gctl = 0x00101001u;
      qm.gsts = 0x7e800001u;
      qm.usbsts = kUsbStsHalted;
      CHECK(standalone::quiesceDwc3ForSmmu([&](uint64_t pa) { return qm.rd(pa); },
                                           [&](uint64_t pa, uint32_t v) { qm.wr(pa, v); },
                                           [](uint32_t) {}, &why));
      CHECK(qm.writes.empty());
    }
    // Host halt timeout -> fails cleanly
    {
      QuiesceModel qm;
      qm.gctl = 0x00101001u;
      qm.gsts = 0x7e800001u;
      qm.pollsLeft = -1;
      CHECK(!standalone::quiesceDwc3ForSmmu([&](uint64_t pa) { return qm.rd(pa); },
                                            [&](uint64_t pa, uint32_t v) { qm.wr(pa, v); },
                                            [](uint32_t) {}, &why));
      CHECK(why && std::string(why) == "host halt failed");
    }
    // Host invalid CAPLENGTH (0x00 and 0x10) -> fails cleanly
    for (uint32_t badCap : {0x00u, 0x10u}) {
      QuiesceModel qm;
      qm.gctl = 0x00101001u;
      qm.gsts = 0x7e800001u;
      qm.capLen = badCap;
      CHECK(!standalone::quiesceDwc3ForSmmu([&](uint64_t pa) { return qm.rd(pa); },
                                            [&](uint64_t pa, uint32_t v) { qm.wr(pa, v); },
                                            [](uint32_t) {}, &why));
      CHECK(why && std::string(why) == "invalid xHCI CAPLENGTH");
    }
  }

  // 6. Secondary interrupter (ir1/ir2) adaptive polling policy
  CHECK(standalone::ir12PollWaitMs(false, false, 0) == standalone::kIr12IdlePollMs);
  CHECK(standalone::ir12PollWaitMs(false, false, 0, false) == standalone::kIr12IdlePollMs);
  CHECK(standalone::ir12PollWaitMs(false, false, 0, true) == standalone::kIr12ActivePollMs);
  CHECK(standalone::ir12PollWaitMs(true, false, 0) == standalone::kIr12ActivePollMs);
  CHECK(standalone::ir12PollWaitMs(false, true, 1) == 0u);
  CHECK(standalone::ir12PollWaitMs(true, true, 63) == 0u);
  CHECK(standalone::ir12PollWaitMs(false, true, 64) == standalone::kIr12ActivePollMs);
  CHECK(standalone::ir12PollWaitMs(true, true, 64) == standalone::kIr12ActivePollMs);

  CHECK(standalone::ir12PollWaitUs(false, false, 0, false, false) == standalone::kIr12IdlePollUs);
  CHECK(standalone::ir12PollWaitUs(true, false, 0, false, false) == standalone::kIr12ActivePollUs);
  CHECK(standalone::ir12PollWaitUs(false, false, 0, false, true) == standalone::kIr12ActivePollUs);
  CHECK(standalone::ir12PollWaitUs(false, false, 0, true, false) == standalone::kIr12IoPollUs);
  CHECK(standalone::ir12PollWaitUs(false, false, 0, true, true) == standalone::kIr12IoPollUs);
  CHECK(standalone::ir12PollWaitUs(true, true, 1, false, false) == 0u);
  CHECK(standalone::ir12PollWaitUs(true, true, 63, false, false) == 0u);
  CHECK(standalone::ir12PollWaitUs(false, true, 64, false, false) == standalone::kIr12IoPollUs);
  CHECK(standalone::ir12PollWaitUs(true, true, 64, true, true) == standalone::kIr12IoPollUs);

  if (failures) {
    std::printf("standalone_policy_host: %d FAILURE(S)\n", failures);
    return 1;
  }
  std::printf("standalone_policy_host: all passed\n");
  return 0;
}
