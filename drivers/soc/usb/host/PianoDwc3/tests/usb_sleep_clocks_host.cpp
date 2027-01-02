// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for UsbSleepClocks.h (ASan/UBSan).
#include "UsbSleepClocks.h"
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace pianousb;
using namespace pianohw;

static int gFailures = 0;
#define CHECK(cond)                                                             \
  do {                                                                          \
    if (!(cond)) {                                                              \
      std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);               \
      ++gFailures;                                                              \
    }                                                                           \
  } while (0)

struct WriteOp {
  uint64_t addr;
  uint32_t value;
};

struct MockSleepHal {
  std::map<uint32_t, uint32_t> gccRegs;
  uint32_t tcsr2 = kTcsrClkRefEnable;
  uint32_t tcsr3 = kTcsrClkRefEnable;
  std::map<uint32_t, bool> branchStuckOn;
  std::map<uint32_t, bool> branchStuckOff;
  std::map<uint32_t, bool> branchNoOffOnDisable;
  std::map<uint32_t, bool> gdscStuckOn;
  std::map<uint32_t, bool> gdscStuckOff;
  std::map<uint32_t, bool> unreadable;
  std::vector<WriteOp> writes;
  uint64_t reads = 0;
  uint64_t delayUs = 0;

  MockSleepHal()
  {
    for (unsigned i = 0; i < kSleepBranchCount; ++i)
      gccRegs[kSleepBranches[i].offset] = kCbcrClkEnable;
    for (unsigned i = 0; i < kSleepGdscCount; ++i) {
      gccRegs[kSleepGdscs[i]] = kGdscPwrOn | kGdscRetainFf;
      gccRegs[kSleepGdscs[i] + kGdscCfgOff] = kGdscPowerUpComplete;
    }
    // Model phy_pipe (BRANCH_HALT_SKIP) and aggre/cfg_noc (HWCG-voted) not asserting CLK_OFF on disable.
    branchNoOffOnDisable[kGccUsb3PhyPipe] = true;
    branchNoOffOnDisable[kGccAggreUsb3Axi] = true;
    branchNoOffOnDisable[kGccCfgNocUsb3Axi] = true;
  }

  uint32_t gcc(uint32_t off)
  {
    ++reads;
    if (unreadable[off]) return ~0u;
    return gccRegs[off];
  }

  void gccWrite(uint32_t off, uint32_t v)
  {
    writes.push_back({kGcc + off, v});
    gccRegs[off] = v;
    for (unsigned i = 0; i < kSleepBranchCount; ++i) {
      if (kSleepBranches[i].offset != off) continue;
      if (v & kCbcrClkEnable) {
        if (branchStuckOff[off]) gccRegs[off] |= kCbcrClkOff;
        else gccRegs[off] &= ~kCbcrClkOff;
      } else {
        if (branchStuckOn[off] || branchNoOffOnDisable[off]) gccRegs[off] &= ~kCbcrClkOff;
        else gccRegs[off] |= kCbcrClkOff;
      }
      return;
    }
    for (unsigned i = 0; i < kSleepGdscCount; ++i) {
      if (kSleepGdscs[i] != off) continue;
      if (v & kGdscSwCollapse) {
        if (!gdscStuckOn[off]) {
          gccRegs[off] &= ~kGdscPwrOn;
          gccRegs[off + kGdscCfgOff] &= ~kGdscPowerUpComplete;
        }
      } else {
        if (!gdscStuckOff[off]) {
          gccRegs[off] |= kGdscPwrOn;
          gccRegs[off + kGdscCfgOff] |= kGdscPowerUpComplete;
        }
      }
      return;
    }
  }

  uint32_t tcsrUsb2()
  {
    ++reads;
    return tcsr2;
  }
  void tcsrUsb2Write(uint32_t v)
  {
    writes.push_back({kTcsrUsb2ClkRef, v});
    tcsr2 = v;
  }
  uint32_t tcsrUsb3()
  {
    ++reads;
    return tcsr3;
  }
  void tcsrUsb3Write(uint32_t v)
  {
    writes.push_back({kTcsrUsb3ClkRef, v});
    tcsr3 = v;
  }
  void udelay(unsigned us) { delayUs += us; }
};

static void testDefaultDisabledZeroMmio()
{
  MockSleepHal h;
  SleepPowerState st;
  const SleepPowerResult down = sleepPowerSuspend(h, false, true, kHoStarting, st);
  CHECK(down.skipped && std::strcmp(down.skipReason, "disabled") == 0);
  CHECK(!down.ok() && !st.suspended);
  CHECK(h.reads == 0 && h.writes.empty());

  const SleepWakeResult wake = sleepPowerResume(h, false, st);
  CHECK(wake.skipped && std::strcmp(wake.skipReason, "disabled") == 0);
  CHECK(!wake.ok() && !st.suspended);
  CHECK(h.reads == 0 && h.writes.empty());
}

static void testHaltFailureAndUnsafeAbort()
{
  {
    MockSleepHal h;
    SleepPowerState st;
    const SleepPowerResult down = sleepPowerSuspend(h, true, false, kHoStarting, st);
    CHECK(down.skipped && std::strcmp(down.skipReason, "halt-failed") == 0);
    CHECK(!st.suspended && h.reads == 0 && h.writes.empty());
  }
  {
    MockSleepHal h;
    SleepPowerState st;
    const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoUnsafe, st);
    CHECK(down.skipped && std::strcmp(down.skipReason, "handoff-unsafe") == 0);
    CHECK(!st.suspended && h.reads == 0 && h.writes.empty());
  }
  {
    MockSleepHal h;
    SleepPowerState st;
    const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoReleased, st);
    CHECK(down.skipped && std::strcmp(down.skipReason, "handoff-released") == 0);
    CHECK(!st.suspended && h.reads == 0 && h.writes.empty());
  }
}

static void testExactOrderSuspendAndReverseWake()
{
  MockSleepHal h;
  SleepPowerState st;
  // Clear kGdscRetainFf on usb30 and inject stale kGdscSwCollapse on usb3_phy to verify
  // sleepPowerDown preserves RETAIN_FF and NEVER sets SW_COLLAPSE on PWRSTS_RET_ON GDSCs.
  h.gccRegs[kGccUsb30Gdsc] = kGdscPwrOn;
  h.gccRegs[kGccUsb3PhyGdsc] = kGdscPwrOn | kGdscSwCollapse | kGdscRetainFf;

  const std::vector<uint64_t> expectedSuspend = {
    kGcc + kGccUsb30Master,
    kGcc + kGccUsb30MockUtmi,
    kGcc + kGccUsb30Sleep,
    kGcc + kGccUsb3PhyPipe,
    kGcc + kGccUsb3PhyAux,
    kGcc + kGccUsb3PhyComAux,
    kGcc + kGccAggreUsb3Axi,
    kGcc + kGccCfgNocUsb3Axi,
    kGcc + kGccUsb30Gdsc,
    kGcc + kGccUsb3PhyGdsc,
    kTcsrUsb2ClkRef,
    kTcsrUsb3ClkRef,
  };

  const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoStarting, st);
  CHECK(down.ok() && down.clocksOff && down.retentionPrepared && down.tcsrCleared && !down.rolledBack);
  CHECK(down.branchesGated == 8 && down.gdscsPrepared == 2 && down.timeoutOffset == 0);
  CHECK(down.usb2Cleared && down.usb3Cleared && st.suspended);
  CHECK(down.before.enableMask() == 0xff && down.after.enableMask() == 0x00);
  CHECK(h.writes.size() == expectedSuspend.size());
  for (size_t i = 0; i < expectedSuspend.size(); ++i)
    CHECK(h.writes[i].addr == expectedSuspend[i]);
  // CRITICAL: kGdscSwCollapse must NEVER be written to usb30_gdsc or usb3_phy_gdsc; kGdscRetainFf MUST be set.
  for (const auto &w : h.writes) {
    if (w.addr == kGcc + kGccUsb30Gdsc || w.addr == kGcc + kGccUsb3PhyGdsc) {
      CHECK((w.value & kGdscSwCollapse) == 0u);
      CHECK((w.value & kGdscRetainFf) != 0u);
    }
  }
  CHECK((h.gccRegs[kGccUsb30Gdsc] & (kGdscSwCollapse | kGdscRetainFf)) == kGdscRetainFf);
  CHECK((h.gccRegs[kGccUsb3PhyGdsc] & (kGdscSwCollapse | kGdscRetainFf)) == kGdscRetainFf);
  CHECK((h.tcsr2 & kTcsrClkRefEnable) == 0 && (h.tcsr3 & kTcsrClkRefEnable) == 0);

  // Simulate CX collapse dropping POWER_UP_COMPLETE during system sleep -> wake must uncollapse both GDSCs.
  h.gccRegs[kGccUsb30Gdsc + kGdscCfgOff] &= ~kGdscPowerUpComplete;
  h.gccRegs[kGccUsb3PhyGdsc + kGdscCfgOff] &= ~kGdscPowerUpComplete;
  h.writes.clear();
  const SleepWakeResult wake = sleepPowerResume(h, true, st);
  CHECK(wake.ok() && wake.gdscOn && wake.clocksOn && wake.usb30WasCollapsed);
  CHECK(wake.branchesEnabled == 8 && wake.timeoutOffset == 0 && !st.suspended);
  CHECK(wake.before.enableMask() == 0x00 && wake.after.enableMask() == 0xff);
  CHECK(h.writes.size() == expectedSuspend.size());
  for (size_t i = 0; i < expectedSuspend.size(); ++i)
    CHECK(h.writes[i].addr == expectedSuspend[expectedSuspend.size() - 1 - i]);
  CHECK((h.tcsr2 & kTcsrClkRefEnable) != 0 && (h.tcsr3 & kTcsrClkRefEnable) != 0);
  CHECK((h.gccRegs[kGccUsb30Gdsc + kGdscCfgOff] & kGdscPowerUpComplete) != 0);
  CHECK((h.gccRegs[kGccUsb3PhyGdsc + kGdscCfgOff] & kGdscPowerUpComplete) != 0);
}

static void testDoubleSuspendAndDoubleResumeIdempotent()
{
  MockSleepHal h;
  SleepPowerState st;

  // Resume before any suspend: zero MMIO.
  const SleepWakeResult earlyWake = sleepPowerResume(h, true, st);
  CHECK(earlyWake.skipped && std::strcmp(earlyWake.skipReason, "not-suspended") == 0);
  CHECK(h.reads == 0 && h.writes.empty());

  // First suspend succeeds.
  CHECK(sleepPowerSuspend(h, true, true, kHoStarting, st).ok());
  CHECK(st.suspended);

  // Second suspend: zero MMIO.
  const uint64_t r1 = h.reads;
  const size_t w1 = h.writes.size();
  const SleepPowerResult dupSuspend = sleepPowerSuspend(h, true, true, kHoStarting, st);
  CHECK(dupSuspend.skipped && std::strcmp(dupSuspend.skipReason, "already-suspended") == 0);
  CHECK(h.reads == r1 && h.writes.size() == w1 && st.suspended);

  // First resume succeeds.
  CHECK(sleepPowerResume(h, true, st).ok());
  CHECK(!st.suspended);

  // Second resume: zero MMIO.
  const uint64_t r2 = h.reads;
  const size_t w2 = h.writes.size();
  const SleepWakeResult dupWake = sleepPowerResume(h, true, st);
  CHECK(dupWake.skipped && std::strcmp(dupWake.skipReason, "not-suspended") == 0);
  CHECK(h.reads == r2 && h.writes.size() == w2 && !st.suspended);
}

static void testStuckClkOffRollsBackAndIsBounded()
{
  MockSleepHal h;
  SleepPowerState st;
  h.branchStuckOn[kGccUsb3PhyAux] = true;
  const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoStarting, st);
  CHECK(!down.ok() && !down.clocksOff && down.rolledBack && down.rollbackOk);
  CHECK(down.timeoutOffset == kGccUsb3PhyAux && down.gdscsPrepared == 0 && !down.tcsrCleared);
  CHECK(!st.suspended);
  CHECK(h.delayUs >= kSleepBranchPollUs && h.delayUs <= kSleepBranchPollUs * 4);
  // All branches must be back enabled; GDSCs and TCSR untouched.
  for (unsigned i = 0; i < kSleepBranchCount; ++i)
    CHECK((h.gccRegs[kSleepBranches[i].offset] & kCbcrClkEnable) != 0);
  CHECK((h.gccRegs[kGccUsb30Gdsc + kGdscCfgOff] & kGdscPowerUpComplete) != 0);
  CHECK((h.gccRegs[kGccUsb3PhyGdsc + kGdscCfgOff] & kGdscPowerUpComplete) != 0);
  CHECK((h.tcsr2 & kTcsrClkRefEnable) != 0 && (h.tcsr3 & kTcsrClkRefEnable) != 0);
}

static void testHwCtlVotedWake()
{
  MockSleepHal h;
  SleepPowerState st;
  CHECK(sleepPowerSuspend(h, true, true, kHoStarting, st).ok());
  h.gccRegs[kGccAggreUsb3Axi] |= kCbcrHwCtl;
  h.gccRegs[kGccCfgNocUsb3Axi] |= kCbcrHwCtl;
  h.branchStuckOff[kGccAggreUsb3Axi] = true;
  h.branchStuckOff[kGccCfgNocUsb3Axi] = true;
  const SleepWakeResult wake = sleepPowerResume(h, true, st);
  CHECK(wake.ok() && wake.timeoutOffset == 0 && !st.suspended);
}

static void testStuckGdscCollapseAndWake()
{
  // PWRSTS_RET_ON: when RETAIN_FF is already set and SW_COLLAPSE=0, sleepPowerDown performs
  // zero GDSC writes (never writes SW_COLLAPSE) and succeeds without waiting for POWER_UP_COMPLETE=0.
  {
    MockSleepHal h;
    SleepPowerState st;
    h.gdscStuckOn[kGccUsb3PhyGdsc] = true;
    const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoStarting, st);
    CHECK(down.ok() && down.clocksOff && down.retentionPrepared && !down.rolledBack && down.tcsrCleared);
    CHECK(down.gdscsPrepared == 2 && st.suspended);
    for (const auto &w : h.writes) {
      CHECK(w.addr != kGcc + kGccUsb30Gdsc && w.addr != kGcc + kGccUsb3PhyGdsc);
    }
    CHECK((h.gccRegs[kGccUsb30Gdsc] & kGdscSwCollapse) == 0u);
    CHECK((h.gccRegs[kGccUsb3PhyGdsc] & kGdscSwCollapse) == 0u);
    CHECK((h.gccRegs[kGccUsb30Gdsc] & kGdscRetainFf) != 0u);
    CHECK((h.gccRegs[kGccUsb3PhyGdsc] & kGdscRetainFf) != 0u);
    // Resume when CX stayed powered (POWER_UP_COMPLETE remained 1) succeeds immediately.
    const SleepWakeResult wake = sleepPowerResume(h, true, st);
    CHECK(wake.ok() && wake.gdscOn && wake.clocksOn && !wake.usb30WasCollapsed && !st.suspended);
  }
  // Unreadable GDSC CFG register aborts and rolls back all 8 branch clocks cleanly.
  {
    MockSleepHal h;
    SleepPowerState st;
    h.unreadable[kGccUsb3PhyGdsc + kGdscCfgOff] = true;
    const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoStarting, st);
    CHECK(!down.ok() && down.clocksOff && !down.retentionPrepared && down.rolledBack && down.rollbackOk);
    CHECK(down.gdscsPrepared == 1 && down.timeoutOffset == kGccUsb3PhyGdsc && !down.tcsrCleared);
    CHECK(!st.suspended);
    for (unsigned i = 0; i < kSleepBranchCount; ++i)
      CHECK((h.gccRegs[kSleepBranches[i].offset] & kCbcrClkEnable) != 0);
    CHECK((h.tcsr2 & kTcsrClkRefEnable) != 0 && (h.tcsr3 & kTcsrClkRefEnable) != 0);
  }
  // Stuck usb30_gdsc on wake (after CX collapse dropped POWER_UP_COMPLETE): leaves branches disabled, keeps suspended=true.
  {
    MockSleepHal h;
    SleepPowerState st;
    CHECK(sleepPowerSuspend(h, true, true, kHoStarting, st).ok());
    h.gccRegs[kGccUsb30Gdsc + kGdscCfgOff] &= ~kGdscPowerUpComplete;
    h.delayUs = 0;
    h.gdscStuckOff[kGccUsb30Gdsc] = true;
    const SleepWakeResult w1 = sleepPowerResume(h, true, st);
    CHECK(!w1.ok() && !w1.gdscOn && w1.branchesEnabled == 0 && w1.timeoutOffset == kGccUsb30Gdsc);
    CHECK(st.suspended);
    CHECK(h.delayUs >= kSleepGdscPollUs && h.delayUs <= kSleepGdscPollUs * 2);
    for (unsigned i = 0; i < kSleepBranchCount; ++i)
      CHECK((h.gccRegs[kSleepBranches[i].offset] & kCbcrClkEnable) == 0);
    // Clear fault and retry resume cleanly.
    h.gdscStuckOff[kGccUsb30Gdsc] = false;
    const SleepWakeResult w2 = sleepPowerResume(h, true, st);
    CHECK(w2.ok() && !st.suspended);
  }
  // Stuck branch CLK_OFF on wake (HW_CTL == 0).
  {
    MockSleepHal h;
    SleepPowerState st;
    CHECK(sleepPowerSuspend(h, true, true, kHoStarting, st).ok());
    h.delayUs = 0;
    h.branchStuckOff[kGccAggreUsb3Axi] = true;
    const SleepWakeResult w = sleepPowerResume(h, true, st);
    CHECK(!w.ok() && w.gdscOn && !w.clocksOn && w.timeoutOffset == kGccAggreUsb3Axi);
    CHECK(!st.suspended);
    CHECK(h.delayUs >= kSleepGdscPollUs && h.delayUs <= kSleepGdscPollUs * 2);
  }
}

static void testPartialTcsrAndUnreadableMmio()
{
  // Only usb2 clkref enabled before suspend -> only usb2 cleared and restored.
  {
    MockSleepHal h;
    SleepPowerState st;
    h.tcsr3 = 0;
    const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoStarting, st);
    CHECK(down.ok() && down.usb2Cleared && !down.usb3Cleared && down.tcsrCleared);
    CHECK(h.tcsr2 == 0 && h.tcsr3 == 0);
    h.writes.clear();
    const SleepWakeResult wake = sleepPowerResume(h, true, st);
    CHECK(wake.ok() && h.tcsr2 == kTcsrClkRefEnable && h.tcsr3 == 0);
    for (const auto &w : h.writes) CHECK(w.addr != kTcsrUsb3ClkRef);
  }
  // Unreadable GCC register aborts and rolls back without writing ~0u.
  {
    MockSleepHal h;
    SleepPowerState st;
    h.unreadable[kGccUsb30Sleep] = true;
    const SleepPowerResult down = sleepPowerSuspend(h, true, true, kHoStarting, st);
    CHECK(!down.ok() && down.rolledBack && down.timeoutOffset == kGccUsb30Sleep && !st.suspended);
    for (const auto &w : h.writes) CHECK(w.value != ~0u && w.value != (~0u & ~kCbcrClkEnable));
  }
}

int main()
{
  testDefaultDisabledZeroMmio();
  testHaltFailureAndUnsafeAbort();
  testExactOrderSuspendAndReverseWake();
  testDoubleSuspendAndDoubleResumeIdempotent();
  testStuckClkOffRollsBackAndIsBounded();
  testHwCtlVotedWake();
  testStuckGdscCollapseAndWake();
  testPartialTcsrAndUnreadableMmio();
  std::printf("usb_sleep_clocks_host: %s (%d failures)\n", gFailures ? "FAILED" : "ok", gFailures);
  return gFailures ? 1 : 0;
}
