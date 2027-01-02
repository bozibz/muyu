// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8635 (muyu) USB30 / eUSB2 PHY s2idle clock gating, GDSC retention,
// and TCSR clkref teardown sequence, controlled by piano-usb-sleep-clk (default 1).
//
// Ordering:
//   suspend: DWC3 halt confirmed -> gate 8 GCC branches -> prepare 2 GDSCs for retention -> clear TCSR clkrefs (usb2, usb3)
//   resume:  restore TCSR clkrefs (usb3, usb2) -> uncollapse 2 GDSCs (phy, usb30) -> enable 8 GCC branches (reverse)
//
// Verified SM8635 offsets (PianoUsbHw.h, stock gcc-cliffs.ko & tcsrcc-pineapple.ko):
//   GCC 0x00100000: usb30_gdsc 0x39004 (+0x4 CFG 0x39008), usb3_phy_gdsc 0x50018 (+0x4 CFG 0x5001c),
//                   master 0x39018, sleep 0x39024, mock_utmi 0x39028,
//                   phy_aux 0x39060, phy_com_aux 0x39064, phy_pipe 0x39068,
//                   cfg_noc_usb3_axi 0x39088, aggre_usb3_axi 0x3908c.
//   TCSR 0x01f40000: usb2_clkref +0xb1118 (0x01ff1118), usb3_clkref +0xb1108 (0x01ff1108).
//
// Unverified gcc-cliffs.ko flag/bit assumptions (confirm on target with telemetry before making default):
//   - kGccUsb3PhyPipe (0x39068): assumed BRANCH_HALT_SKIP (wait 10 us without polling CLK_OFF).
//   - kGccAggreUsb3Axi (0x3908c) / kGccCfgNocUsb3Axi (0x39088): BRANCH_HALT_VOTED noted in PianoUsbHw.h;
//     assumed hwcg_bit = 1 (kCbcrHwCtl = 1u << 1), so disable waits 10 us without polling CLK_OFF == 1,
//     and wake skips CLK_OFF == 0 poll only when HW_CTL bit 1 is set.
//   - kGccUsb30Gdsc (0x39004) / kGccUsb3PhyGdsc (0x50018): assumed POLL_CFG_GDSCR (poll CFG_GDSCR +0x4
//     bit 16 POWER_UP_COMPLETE rather than GDSCR bit 31 PWR_ON), PWRSTS_RET_ON | RETAIN_FF_ENABLE (b11),
//     and kGdscWaits on usb30_gdsc. Telemetry prints both GDSCR and CFG_GDSCR for verification.
#pragma once
#include <stdint.h>
#include "PianoUsbHw.h"
#include "UsbHandoff.h"

namespace pianousb {

constexpr uint32_t kCbcrHwCtl = 1u << 1;
constexpr uint32_t kTcsrClkRefEnable = 1u << 0;

enum class HaltCheck : uint8_t { kHalt, kSkip, kVoted };
struct SleepBranch {
  uint32_t offset;
  HaltCheck halt;
};

// Suspend order; wake iterates strictly in reverse (kSleepBranchCount - 1 down to 0).
constexpr SleepBranch kSleepBranches[] = {
  {pianohw::kGccUsb30Master, HaltCheck::kHalt},     // bit 0: 0x39018
  {pianohw::kGccUsb30MockUtmi, HaltCheck::kHalt},   // bit 1: 0x39028
  {pianohw::kGccUsb30Sleep, HaltCheck::kHalt},      // bit 2: 0x39024
  {pianohw::kGccUsb3PhyPipe, HaltCheck::kSkip},     // bit 3: 0x39068 (unverified BRANCH_HALT_SKIP on gcc-cliffs)
  {pianohw::kGccUsb3PhyAux, HaltCheck::kHalt},      // bit 4: 0x39060
  {pianohw::kGccUsb3PhyComAux, HaltCheck::kHalt},   // bit 5: 0x39064
  {pianohw::kGccAggreUsb3Axi, HaltCheck::kVoted},   // bit 6: 0x3908c (unverified hwcg_bit=1 on gcc-cliffs)
  {pianohw::kGccCfgNocUsb3Axi, HaltCheck::kVoted},  // bit 7: 0x39088 (unverified hwcg_bit=1 on gcc-cliffs)
};
constexpr unsigned kSleepBranchCount = sizeof(kSleepBranches) / sizeof(kSleepBranches[0]);

// Suspend order; wake iterates strictly in reverse (usb3_phy_gdsc then usb30_gdsc).
constexpr uint32_t kSleepGdscs[] = {
  pianohw::kGccUsb30Gdsc,    // 0x39004 (CFG 0x39008)
  pianohw::kGccUsb3PhyGdsc,  // 0x50018 (CFG 0x5001c)
};
constexpr unsigned kSleepGdscCount = sizeof(kSleepGdscs) / sizeof(kSleepGdscs[0]);

// Bounded poll limits (microseconds).
constexpr unsigned kSleepBranchPollUs = 1000;
constexpr unsigned kSleepGdscPollUs = 10000;
constexpr unsigned kSleepPollStepUs = 10;

struct SleepPowerSnapshot {
  uint32_t gdsc[kSleepGdscCount] = {};
  uint32_t gdscCfg[kSleepGdscCount] = {};
  uint32_t branch[kSleepBranchCount] = {};
  uint32_t tcsrUsb2 = 0;
  uint32_t tcsrUsb3 = 0;

  uint8_t enableMask() const
  {
    uint8_t mask = 0;
    for (unsigned i = 0; i < kSleepBranchCount; ++i)
      if (branch[i] != ~0u && (branch[i] & pianohw::kCbcrClkEnable)) mask |= uint8_t(1u << i);
    return mask;
  }
  uint8_t offMask() const
  {
    uint8_t mask = 0;
    for (unsigned i = 0; i < kSleepBranchCount; ++i)
      if (branch[i] != ~0u && (branch[i] & pianohw::kCbcrClkOff)) mask |= uint8_t(1u << i);
    return mask;
  }
};

struct SleepPowerState {
  bool suspended = false;
  bool usb2Cleared = false;
  bool usb3Cleared = false;
};

struct SleepPowerResult {
  bool skipped = false;
  const char *skipReason = nullptr;
  bool clocksOff = false;
  bool retentionPrepared = false;
  bool tcsrCleared = false;
  bool usb2Cleared = false;
  bool usb3Cleared = false;
  bool rolledBack = false;
  bool rollbackOk = true;
  uint8_t branchesGated = 0;
  uint8_t gdscsPrepared = 0;
  uint32_t timeoutOffset = 0;
  SleepPowerSnapshot before{};
  SleepPowerSnapshot after{};

  bool ok() const { return !skipped && clocksOff && retentionPrepared; }
};

struct SleepWakeResult {
  bool skipped = false;
  const char *skipReason = nullptr;
  bool gdscOn = false;
  bool clocksOn = false;
  bool usb30WasCollapsed = false;
  uint8_t branchesEnabled = 0;
  uint32_t timeoutOffset = 0;
  SleepPowerSnapshot before{};
  SleepPowerSnapshot after{};

  bool ok() const { return !skipped && gdscOn && clocksOn; }
};

template <class H>
SleepPowerSnapshot sleepPowerSnapshot(H &h)
{
  SleepPowerSnapshot s;
  for (unsigned i = 0; i < kSleepGdscCount; ++i) {
    s.gdsc[i] = h.gcc(kSleepGdscs[i]);
    s.gdscCfg[i] = h.gcc(kSleepGdscs[i] + pianohw::kGdscCfgOff);
  }
  for (unsigned i = 0; i < kSleepBranchCount; ++i)
    s.branch[i] = h.gcc(kSleepBranches[i].offset);
  s.tcsrUsb2 = h.tcsrUsb2();
  s.tcsrUsb3 = h.tcsrUsb3();
  return s;
}

template <class H>
bool waitSleepGcc(H &h, uint32_t off, uint32_t mask, uint32_t want, unsigned limitUs)
{
  for (unsigned t = 0; t < limitUs; t += kSleepPollStepUs) {
    const uint32_t v = h.gcc(off);
    if (v == ~0u) return false;
    if ((v & mask) == want) return true;
    h.udelay(kSleepPollStepUs);
  }
  const uint32_t v = h.gcc(off);
  return v != ~0u && (v & mask) == want;
}

// POLL_CFG_GDSCR check: CFG_GDSCR (+0x4) bit 16 (POWER_UP_COMPLETE).
template <class H>
bool gdscCfgIsOn(H &h, uint32_t gdsc, bool *readable = nullptr)
{
  const uint32_t cfg = h.gcc(gdsc + pianohw::kGdscCfgOff);
  if (readable) *readable = (cfg != ~0u);
  return cfg != ~0u && (cfg & pianohw::kGdscPowerUpComplete) != 0;
}

template <class H>
bool waitGdscCfgState(H &h, uint32_t gdsc, bool wantOn)
{
  using namespace pianohw;
  return waitSleepGcc(h, gdsc + kGdscCfgOff, kGdscPowerUpComplete,
                      wantOn ? kGdscPowerUpComplete : 0u, kSleepGdscPollUs);
}

template <class H>
bool uncollapseGdsc(H &h, uint32_t gdsc)
{
  using namespace pianohw;
  const uint32_t g = h.gcc(gdsc);
  if (g == ~0u) return false;
  if (gdsc == kGccUsb30Gdsc)
    h.gccWrite(gdsc, (g & ~(kGdscSwCollapse | kGdscWaitMask)) | kGdscWaits | kGdscRetainFf);
  else
    h.gccWrite(gdsc, (g & ~kGdscSwCollapse) | kGdscRetainFf);
  return true;
}

template <class H>
bool rollbackSleepBranches(H &h, uint32_t gatedMask)
{
  using namespace pianohw;
  bool ok = true;
  for (unsigned j = kSleepBranchCount; j-- > 0;) {
    if (!(gatedMask & (1u << j))) continue;
    const SleepBranch &b = kSleepBranches[j];
    const uint32_t v = h.gcc(b.offset);
    if (v == ~0u) {
      ok = false;
      continue;
    }
    h.gccWrite(b.offset, v | kCbcrClkEnable);
    if (b.halt == HaltCheck::kHalt || (b.halt == HaltCheck::kVoted && !(v & kCbcrHwCtl))) {
      if (!waitSleepGcc(h, b.offset, kCbcrClkOff, 0u, kSleepBranchPollUs)) ok = false;
    } else {
      h.udelay(kSleepPollStepUs);
    }
  }
  return ok;
}

// Pure suspend sequence (assumes caller already confirmed DWC3 halt).
// Any branch or GDSC failure rolls back already-changed registers in reverse order
// before touching TCSR clkrefs, leaving the hardware powered on.
template <class H>
SleepPowerResult sleepPowerDown(H &h)
{
  using namespace pianohw;
  SleepPowerResult res;
  res.before = sleepPowerSnapshot(h);
  uint32_t gatedMask = 0;

  // 1. Gate all 8 USB30/PHY GCC branch clocks.
  for (unsigned i = 0; i < kSleepBranchCount; ++i) {
    const SleepBranch &b = kSleepBranches[i];
    const uint32_t v = h.gcc(b.offset);
    if (v == ~0u) {
      res.timeoutOffset = b.offset;
      res.rolledBack = true;
      res.rollbackOk = rollbackSleepBranches(h, gatedMask);
      res.after = sleepPowerSnapshot(h);
      return res;
    }
    if (v & kCbcrClkEnable) {
      h.gccWrite(b.offset, v & ~kCbcrClkEnable);
      gatedMask |= (1u << i);
      ++res.branchesGated;
    }
    if (b.halt == HaltCheck::kHalt) {
      if (!waitSleepGcc(h, b.offset, kCbcrClkOff, kCbcrClkOff, kSleepBranchPollUs)) {
        res.timeoutOffset = b.offset;
        res.rolledBack = true;
        res.rollbackOk = rollbackSleepBranches(h, gatedMask);
        res.after = sleepPowerSnapshot(h);
        return res;
      }
    } else {
      h.udelay(kSleepPollStepUs);
    }
  }
  res.clocksOff = true;

  // 2. USB30 and USB3_PHY GDSCs are PWRSTS_RET_ON (ref: yzddmr6/onepluspad-2pro-macos
  //    UsbSleep.h:181,200, c5dee36, BSD-2-Clause-Patent): hardware enters retention
  //    automatically when CX collapses. Retain kGdscRetainFf ONLY and NEVER set
  //    kGdscSwCollapse (which would reset DWC3/QMP state instead of retaining it).
  for (unsigned i = 0; i < kSleepGdscCount; ++i) {
    const uint32_t gdsc = kSleepGdscs[i];
    const uint32_t g = h.gcc(gdsc);
    bool cfgReadable = false;
    (void)gdscCfgIsOn(h, gdsc, &cfgReadable);
    if (g == ~0u || !cfgReadable) {
      res.timeoutOffset = gdsc;
      res.rolledBack = true;
      res.rollbackOk = rollbackSleepBranches(h, gatedMask);
      res.after = sleepPowerSnapshot(h);
      return res;
    }
    if ((g & kGdscSwCollapse) || !(g & kGdscRetainFf)) {
      h.gccWrite(gdsc, (g & ~kGdscSwCollapse) | kGdscRetainFf);
    }
    ++res.gdscsPrepared;
  }
  res.retentionPrepared = (res.gdscsPrepared == kSleepGdscCount);

  // 3. Clear TCSR clkref enables (USB2 then USB3; wake reverses USB3 then USB2).
  const uint32_t u2 = h.tcsrUsb2();
  if (u2 != ~0u && (u2 & kTcsrClkRefEnable)) {
    h.tcsrUsb2Write(u2 & ~kTcsrClkRefEnable);
    res.usb2Cleared = true;
  }
  const uint32_t u3 = h.tcsrUsb3();
  if (u3 != ~0u && (u3 & kTcsrClkRefEnable)) {
    h.tcsrUsb3Write(u3 & ~kTcsrClkRefEnable);
    res.usb3Cleared = true;
  }
  res.tcsrCleared = res.usb2Cleared || res.usb3Cleared;
  res.after = sleepPowerSnapshot(h);
  return res;
}

// Exact reverse wake sequence:
//   1. Restore TCSR clkrefs (USB3 then USB2, only those cleared / requested).
//   2. Uncollapse GDSCs (USB3_PHY then USB30).
//   3. Re-enable the 8 GCC branches in strict reverse order (cfg_noc_axi .. master).
template <class H>
SleepWakeResult sleepPowerUp(H &h, bool restoreUsb2 = true, bool restoreUsb3 = true)
{
  using namespace pianohw;
  SleepWakeResult res;
  res.before = sleepPowerSnapshot(h);

  // 1. Restore TCSR clkrefs (reverse of suspend: USB3 then USB2).
  if (restoreUsb3) {
    const uint32_t u3 = h.tcsrUsb3();
    if (u3 != ~0u && !(u3 & kTcsrClkRefEnable)) h.tcsrUsb3Write(u3 | kTcsrClkRefEnable);
  }
  if (restoreUsb2) {
    const uint32_t u2 = h.tcsrUsb2();
    if (u2 != ~0u && !(u2 & kTcsrClkRefEnable)) h.tcsrUsb2Write(u2 | kTcsrClkRefEnable);
  }

  // 2. Uncollapse GDSCs in strict reverse order (USB3_PHY then USB30).
  res.gdscOn = true;
  for (unsigned i = kSleepGdscCount; i-- > 0;) {
    const uint32_t gdsc = kSleepGdscs[i];
    const uint32_t g = h.gcc(gdsc);
    bool cfgReadable = false;
    const bool isOn = gdscCfgIsOn(h, gdsc, &cfgReadable);
    if (g == ~0u || !cfgReadable) {
      res.gdscOn = false;
      res.timeoutOffset = gdsc;
      res.after = sleepPowerSnapshot(h);
      return res;
    }
    if (gdsc == kGccUsb30Gdsc) res.usb30WasCollapsed = !isOn;
    if (!isOn || (g & kGdscSwCollapse)) {
      if (!uncollapseGdsc(h, gdsc)) {
        res.gdscOn = false;
        res.timeoutOffset = gdsc;
        res.after = sleepPowerSnapshot(h);
        return res;
      }
    }
    if (!waitGdscCfgState(h, gdsc, true)) {
      res.gdscOn = false;
      if (!res.timeoutOffset) res.timeoutOffset = gdsc;
      res.after = sleepPowerSnapshot(h);
      return res;
    }
  }

  // 3. Re-enable the 8 GCC branch clocks in strict reverse order.
  res.clocksOn = true;
  for (unsigned i = kSleepBranchCount; i-- > 0;) {
    const SleepBranch &b = kSleepBranches[i];
    const uint32_t v = h.gcc(b.offset);
    if (v == ~0u) {
      res.clocksOn = false;
      if (!res.timeoutOffset) res.timeoutOffset = b.offset;
      continue;
    }
    const bool checkOn = (b.halt == HaltCheck::kHalt) || (b.halt == HaltCheck::kVoted && !(v & kCbcrHwCtl));
    if (!(v & kCbcrClkEnable) || (checkOn && (v & kCbcrClkOff))) {
      h.gccWrite(b.offset, v | kCbcrClkEnable);
      ++res.branchesEnabled;
    }
    if (checkOn) {
      if (!waitSleepGcc(h, b.offset, kCbcrClkOff, 0u, kSleepGdscPollUs)) {
        res.clocksOn = false;
        if (!res.timeoutOffset) res.timeoutOffset = b.offset;
      }
    } else {
      h.udelay(kSleepPollStepUs);
    }
  }
  res.after = sleepPowerSnapshot(h);
  return res;
}

// Guarded suspend entry point:
//   - Zero MMIO when disabled, already suspended, halt failed, kHoUnsafe, or kHoReleased.
template <class H>
SleepPowerResult sleepPowerSuspend(H &h, bool enabled, bool halted, uint32_t handoffState, SleepPowerState &st)
{
  SleepPowerResult res;
  if (!enabled) {
    res.skipped = true;
    res.skipReason = "disabled";
    return res;
  }
  if (st.suspended) {
    res.skipped = true;
    res.skipReason = "already-suspended";
    return res;
  }
  if (handoffState == kHoUnsafe) {
    res.skipped = true;
    res.skipReason = "handoff-unsafe";
    return res;
  }
  if (handoffState == kHoReleased) {
    res.skipped = true;
    res.skipReason = "handoff-released";
    return res;
  }
  if (!halted) {
    res.skipped = true;
    res.skipReason = "halt-failed";
    return res;
  }
  res = sleepPowerDown(h);
  if (res.ok()) {
    st.suspended = true;
    st.usb2Cleared = res.usb2Cleared;
    st.usb3Cleared = res.usb3Cleared;
  }
  return res;
}

// Guarded resume entry point:
//   - Zero MMIO when disabled or not currently suspended.
template <class H>
SleepWakeResult sleepPowerResume(H &h, bool enabled, SleepPowerState &st)
{
  SleepWakeResult res;
  if (!enabled) {
    res.skipped = true;
    res.skipReason = "disabled";
    return res;
  }
  if (!st.suspended) {
    res.skipped = true;
    res.skipReason = "not-suspended";
    return res;
  }
  res = sleepPowerUp(h, st.usb2Cleared, st.usb3Cleared);
  if (res.gdscOn) {
    st.suspended = false;
    st.usb2Cleared = false;
    st.usb3Cleared = false;
  }
  return res;
}

}  // namespace pianousb
