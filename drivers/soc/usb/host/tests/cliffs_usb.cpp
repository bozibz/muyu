// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <map>
#include <string>
#include "QmpPhy.h"
#include "UsbCold.h"
#include "ControllerLoan.h"
#include "PianoUsbcArbiter.h"
#include "DeviceLease.h"
using namespace pianohw;
using namespace pianousbhost;
struct Mock {
  std::map<uint64_t,uint32_t> regs;
  unsigned writes = 0, elapsed = 0;
  bool stuck = false;
  Mock() {
    regs[kGcc+kGccUsb3PhyGdsc] = kGdscPwrOn;
    regs[kGcc+kGccUsb30Gdsc] = kGdscPwrOn;
    regs[kGcc+kGccGpll0Mode] = kPllLockDet;
    regs[kGcc+kGccUsb30Master] = 1;
    regs[kDwc3+kGctl] = kPrtcapDevice << kGctlPrtcapShift;
    regs[kDwc3+kDsts] = kDstsDevCtrlHlt;
  }
  bool glueClocked() { return regs[kGcc+kGccUsb30Master] == 1; }
  uint32_t rd(uint64_t a) { return regs[a]; }
  void wr(uint64_t a, uint32_t v) {
    if (a == kGcc+kUsbReset) assert(rd(kGcc+kComboReset) & 1);
    if (a == kGcc+kComboReset && !(v&1)) assert(!(rd(kGcc+kUsbReset)&1));
    if (a >= kQscratch && a < kQscratch+0x400) assert(glueClocked());
    if (a >= kQmp && a < kQmp+0x3000) assert(a < kQmp+0x2a00);
    if (!stuck && (a == kGcc+kGccUsb30MasterRcg || a == kGcc+kGccUsb30MockUtmiRcg)) v &= ~1u;
    regs[a] = v;
    ++writes;
  }
  void delayUs(unsigned n) { elapsed += n; }
};
int main() {
  static_assert(sizeof muyuQmpInit / sizeof *muyuQmpInit == 165);
  SsTrial trial;
  trial.start(10,true);
  assert(!trial.expired(3009,false) && trial.expired(3010,false) && !trial.expired(3011,false));
  trial.start(20,true);
  assert(!trial.expired(25,true) && !trial.expired(3500,false));
  Mock wake;
  assert(!replayHostGlue(wake) && !wake.writes);
  wake.regs[kDwc3+kGctl] = kPrtcapHost << kGctlPrtcapShift;
  wake.regs[kDwc3+kGsts] = 1;
  wake.regs[kDwc3+kGsnpsid] = 0x33313130u;
  wake.regs[kDwc3+kGuctl1] = 0u;
  wake.regs[kDwc3+kGrxThrCfg] = 0x04f30000u;
  wake.regs[kQscratch+kQsHsPhyCtrl] = kQsUtmiOtgVbusValid | kQsSwSessvldSel | 2;
  wake.regs[kQscratch+kQsSsPhyCtrl] = kQsLane0PwrPresent;
  assert(replayHostGlue(wake) && wake.rd(kQscratch+kQsHsPhyCtrl)==2 && !wake.rd(kQscratch+kQsSsPhyCtrl));
  assert((wake.rd(kDwc3+kGuctl1) & (kGuctl1ResumeOpmodeHsHost | kGuctl1ParkmodeDisable)) ==
         (kGuctl1ResumeOpmodeHsHost | kGuctl1ParkmodeDisable));
  assert(wake.rd(kDwc3+kGrxThrCfg) == 0x00f30000u);
  Mock m;
  m.regs[kQmp+kDpComTypec] = kTypecInvertCc;
  for (unsigned cc : {1u,2u}) {
    QmpDiag diag{};
    assert(qmpUp(m,cc,false,&diag) == Training::usb3);
    assert(std::string(diag.stage) == "ok");
    assert(m.rd(kQmp+kDpComTypec) == cc+1);
    assert(!(m.rd(kQscratch+kExtraInput)&kSsDisable));
    assert(m.rd(kGcc+kGccUsb3PhyPipe) == 1);
    for (auto w : muyuQmpInit) assert(m.rd(kQmp+w.offset) == w.value);
    assert(qmpDown(m));
    assert(m.rd(kQscratch+kExtraInput)&kSsDisable);
    assert(m.rd(kGcc+kGccUsb3PhyPipe) == 0);
  }
  m.regs[kQmp+kPcs+kPcsStatus1] = kPcsPhyStatus;
  {
    QmpDiag diag{};
    assert(qmpUp(m,1,false,&diag) == Training::usb2 && m.elapsed < 60000);
    assert(std::string(diag.stage) == "pcs-lock-timeout" && (diag.pcsStatus1 & kPcsPhyStatus));
    assert(m.rd(kGcc+kGccUsb3PhyPipe) == 0);
  }
  assert(m.rd(kQscratch+kQsGeneralCfg) & kQsPipeUtmiClkSel);
  assert(m.rd(kQscratch+kExtraInput)&kSsDisable);
  Mock dp;
  dp.regs[kQmp+kDpComPhyMode] = kPhyModeDp;
  assert(qmpUp(dp,2) == Training::usb2 && !dp.regs.count(kGcc+kComboReset));
  const auto writes = dp.writes;
  assert(qmpDown(dp) && dp.writes == writes + 4);
  assert(!dp.regs.count(kQmp+kPcs+kPcsSwReset) && !dp.regs.count(kGcc+kPipeMux));
  Mock combo;
  // PAN can announce a shared route before DP_COM switches modes.
  assert(qmpUp(combo,1,true) == Training::usb2 && qmpDown(combo,true));
  assert(!combo.regs.count(kGcc+kComboReset) && !combo.regs.count(kQmp+kDpComTypec));
  assert(!combo.regs.count(kTcsrUsb3ClkRef) && !combo.regs.count(kGcc+kPipeMux));
  Mock cold;
  assert(!coldDevice(cold) && !cold.writes);
  cold.regs[kGcc+kGccUsb30Master] = 0;
  assert(qmpUp(cold,2) == Training::unsafe && !cold.writes);
  Mock blocked = cold;
  blocked.stuck = true;
  assert(!coldDevice(blocked) && blocked.elapsed == 2000 && !blocked.regs.count(kEusb+0x94));
  blocked = cold;
  blocked.regs[kEudEnable] = 1;
  assert(!coldDevice(blocked) && !blocked.writes);
  blocked = cold;
  blocked.regs[kDwc3+kGctl] = kPrtcapHost << kGctlPrtcapShift;
  assert(!coldDevice(blocked) && !blocked.regs.count(kGcc+kGccQusb2PhyBcr));
  assert(coldDevice(cold) && cold.rd(kEusb+0x5c)==0xc8 && cold.rd(kEusb+0x58)==0);
  assert(!(cold.rd(kEusb+0x50)&2) && (cold.rd(kEusb+0x64)&12)==4);
  // Warm-glue / cold-UTMI+PHY fallback helpers (non-fastboot cold boot).
  {
    struct PartialMock : Mock {
      void wr(uint64_t a, uint32_t v) {
        if (a == kGcc+kGccUsb30MockUtmi && (v & 1)) v &= ~kCbcrClkOff;
        Mock::wr(a, v);
      }
    } partial;
    partial.regs[kGcc+kGccUsb30MockUtmi] = kCbcrClkOff;
    partial.regs[kTcsrUsb2ClkRef] = 0;
    const char *why = nullptr;
    assert(ensureDeviceUtmiClocks(partial, &why) && why == nullptr);
    assert(partial.rd(kGcc+kGccUsb30MockUtmi) == 1 && partial.rd(kTcsrUsb2ClkRef) == 1);
    assert(partial.rd(kGcc+kGccUsb30MockUtmiRcg+4) == kRcgMockUtmiCfg);
    // Already-running UTMI and TCSR USB2 ref clock are a zero-write no-op.
    const auto wBefore = partial.writes;
    assert(ensureDeviceUtmiClocks(partial, &why) && partial.writes == wBefore);
    // Active EUD blocks both ensureDeviceUtmiClocks and coldEusb2Phy.
    partial.regs[kEudEnable] = 1;
    assert(!coldEusb2Phy(partial, &why) && partial.writes == wBefore);
    // Host mode blocks coldEusb2Phy.
    partial.regs[kEudEnable] = 0;
    partial.regs[kDwc3+kGctl] = kPrtcapHost << kGctlPrtcapShift;
    assert(!coldEusb2Phy(partial, &why) && partial.writes == wBefore);
    // Running device controller blocks coldEusb2Phy.
    partial.regs[kDwc3+kGctl] = kPrtcapDevice << kGctlPrtcapShift;
    partial.regs[kDwc3+kDctl] = kDctlRunStop;
    assert(!coldEusb2Phy(partial, &why) && partial.writes == wBefore);
    // Halted device mode with glue on and EUD off runs the eUSB2 PHY sequence.
    partial.regs[kDwc3+kDctl] = 0;
    partial.regs[kDwc3+kDsts] = kDstsDevCtrlHlt;
    assert(coldEusb2Phy(partial, &why) && partial.rd(kEusb+0x5c)==0xc8 && partial.rd(kEusb+0x58)==0);
    assert(!(partial.rd(kEusb+0x50)&2) && (partial.rd(kEusb+0x64)&12)==4);
  }
  using namespace pianoucsi;
  muyuadsp::ConnectorEpoch e;
  ConnectorStatus s{};
  s.valid = s.connected = true;
  s.partnerType = kPartnerDfp;
  s.orientation = 0;
  assert(!e.commit(s) && e.maySwap(1,5,10,kModePd));
  assert(!e.maySwap(1,5,3006,kModePd));
  e.swapped = 1;
  assert(!e.maySwap(1,5,10,kModePd));
  s.orientation = 1;
  assert(e.commit(s) && !e.maySwap(1,5,10,kModePd));
  s.connected = false;
  assert(e.commit(s) && !e.maySwap(e.id,5,10,kModePd));
  for (auto f : {kUsbStsHse,kUsbStsHce,kUsbStsHalted,kUsbStsCnr})
    assert(loanFault(f,0,true,0)==LoanEnd::failure);
  assert(loanFault(0,kPortOcc,true,0)==LoanEnd::overcurrent);
  assert(loanFault(0,0,false,0)==LoanEnd::smmuFault && loanFault(0,0,true,1)==LoanEnd::smmuFault);
  for (auto r : {LoanEnd::timeout,LoanEnd::suspend,LoanEnd::retrain,LoanEnd::release})
    assert(loanMustDefer(r,true) && !loanMustDefer(r,false));
  assert(!loanMustDefer(LoanEnd::overcurrent,true));
  using namespace pianousb;
  struct Park {
    bool clocks = true;
    uint32_t size = 0;
    bool clocked() { return clocks; }
    bool deviceRole() { return true; }
    void wr(uint32_t off, uint32_t v) { assert(off==dwc3::GEVNTSIZ); size=v; }
    uint32_t rd(uint32_t off) { return off==dwc3::GEVNTSIZ ? size : off==dwc3::DSTS ? dwc3::DSTS_DEVCTRLHLT : 0; }
    bool halt(unsigned ms) { return ms == 100; }
    void barrier() {}
  } park;
  assert(parkDevice(park,park));
  park.clocks = false;
  assert(!parkDevice(park,park));
  DeviceLease l;
  l.state = kHoDevice;
  auto ok = [] { return true; };
  assert(l.request(kAskRelease,&m,ok,ok) && l.canInspect(&m) && !l.canInspect(&dp));
  assert(!l.request(kAskReclaim,&dp,ok,ok) && l.request(kAskReclaim,&m,ok,ok));
  l.awake = false;
  assert(!l.canPoll() && !l.request(kAskRelease,&m,ok,ok));
}
