// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for PianoDpu SM8635 symmetric IOPlatformSleepAction / IOPlatformWakeAction
// scanout quiesce (DpuSleepScanout.h) integrated with DpuIrqGate.h Dekker SPI 83 suppression.
#include <assert.h>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <thread>
#include "DpuIrqGate.h"
#include "DpuPanel.h"
#include "DpuSleepScanout.h"

namespace {

using namespace pianodpu;
using namespace pianodpu::sleep_scanout;

int gChecks = 0;
int gFailures = 0;

#define CHECK(expr)                                                               \
  do {                                                                            \
    ++gChecks;                                                                    \
    if (!(expr)) {                                                                \
      ++gFailures;                                                                \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);             \
    }                                                                             \
  } while (0)

struct FakeSleepOps {
  DisplayPolicy policy{};
  GateRegs gates{0x00000001u, 0x80000000u, 0x00000001u, 0x00000001u};
  bool intfMapped = true;
  bool lateExternalRace = false;
  bool stallOnStop = false;
  bool stallOnStart = false;
  bool coldSupported = true;
  bool coldOffOk = true;
  bool coldOnOk = true;
  bool dropClockOnWake = false;

  // Simulated INTF0..2 registers (offsets in kIntfWindowSize)
  uint32_t intfTe[3] = {0u, 1u, 1u};
  uint32_t intfSt[3] = {0u, 1u, 1u};
  uint32_t intfCen[3] = {0u, 3u, 3u};
  uint32_t intfFrame[3] = {0u, 100u, 100u};

  // Integrated Dekker IRQ gate (real DpuIrqGate.h!)
  flip::IrqGate irqGate{};
  bool spiEnabled = true;
  uint32_t topIntrEn = 0x14000000u;

  // Counters & call order log
  unsigned readPolicyCalls = 0;
  unsigned gccReads = 0;
  unsigned dispccReads = 0;
  unsigned intfReads = 0;
  unsigned flipBeginCalls = 0;
  unsigned flipEndCalls = 0;
  bool lastFlipEndPaused = false;
  bool lastFlipEndWoke = false;
  unsigned intfWrites = 0;
  unsigned coldOffCalls = 0;
  unsigned coldOnCalls = 0;
  unsigned beforeScanoutCalls = 0;
  unsigned interruptsOnCalls = 0;
  unsigned setQuiescedTrueCalls = 0;
  unsigned setQuiescedFalseCalls = 0;
  bool quiesced = false;
  unsigned orderSeq = 0;
  unsigned beforeScanoutOrder = 0;
  unsigned coldOnOrder = 0;
  unsigned intfStartOrder = 0;
  unsigned interruptsOnOrder = 0;
  unsigned flipEndOrder = 0;

  DisplayPolicy readPolicy()
  {
    ++readPolicyCalls;
    DisplayPolicy p = policy;
    p.externalActive = checkExternalActiveIfNeeded(
        p, intfMapped,
        [this](const char **why) { return clockOpen(why); },
        [this](uint32_t o) { return rdIntf(o); });
    return p;
  }

  bool clockOpen(const char **why)
  {
    return probeClockGateOpen(
        [this]() {
          ++gccReads;
          return gates.gccDispAhb;
        },
        [this](uint32_t off) {
          ++dispccReads;
          if (off == kDispccGdscOff) return gates.mdssGdsc;
          if (off == kDispccAhbOff) return gates.mdssAhb;
          if (off == kDispccMdpOff) return gates.mdssMdp;
          return 0xffffffffu;
        },
        why);
  }
  bool hasIntf() const { return intfMapped; }

  bool externalHeldAfterPause(bool gateOpen)
  {
    if (lateExternalRace) return true;
    return intfMapped && externalIntf0Active([this](uint32_t o) { return rdIntf(o); }, gateOpen);
  }

  uint32_t rdIntf(uint32_t off)
  {
    ++intfReads;
    const unsigned idx = off / kIntfStride;
    const uint32_t reg = off % kIntfStride;
    if (idx >= 3u) return 0xffffffffu;
    if (reg == kIntfTe) return intfTe[idx];
    if (reg == kIntfStatusOff) return intfSt[idx];
    if (reg == kIntfCountEnOff) return intfCen[idx];
    if (reg == kIntfFramesOff) return intfFrame[idx];
    return 0u;
  }

  void wrIntf(uint32_t off, uint32_t v)
  {
    ++intfWrites;
    const unsigned idx = off / kIntfStride;
    const uint32_t reg = off % kIntfStride;
    if (idx >= 3u) return;
    if (reg == kIntfTe) {
      intfTe[idx] = v;
      if (v == 0u) {
        if (!stallOnStop) intfSt[idx] = 0u;
      } else {
        if (!intfStartOrder) intfStartOrder = ++orderSeq;
        if (!stallOnStart) intfSt[idx] = 1u;
      }
    }
  }

  void delayUs(uint32_t us)
  {
    if (us >= kConfirmWindowUs) {
      for (unsigned i = 1; i <= 2; ++i) {
        if (intfSt[i] & 1u) ++intfFrame[i];
      }
    }
  }

  void flipPanelBegin()
  {
    ++flipBeginCalls;
    (void)irqGate.beginSuppress(
        [this]() {
          const uint32_t saved = topIntrEn;
          topIntrEn = 0u;
          return saved;
        },
        [this](bool en) {
          spiEnabled = en;
          return true;
        },
        [](uint32_t) {}, true);
  }

  void flipPanelEnd(bool paused, bool woke)
  {
    ++flipEndCalls;
    lastFlipEndPaused = paused;
    lastFlipEndWoke = woke;
    flipEndOrder = ++orderSeq;
    (void)irqGate.endSuppress(
        paused, true, false,
        [this](uint32_t saved) { topIntrEn = saved; },
        [this](bool en) {
          spiEnabled = en;
          return true;
        });
  }

  void setQuiesced(bool q)
  {
    quiesced = q;
    if (q) ++setQuiescedTrueCalls;
    else ++setQuiescedFalseCalls;
  }

  bool coldOff(unsigned)
  {
    if (!coldSupported) return false;
    ++coldOffCalls;
    if (coldOffOk) {
      gates.mdssGdsc = 0x00000000u;  // GDSC collapsed
      return true;
    }
    return false;
  }

  bool coldOn(unsigned, bool *rebuilt)
  {
    ++coldOnCalls;
    coldOnOrder = ++orderSeq;
    if (rebuilt) *rebuilt = false;
    if (!coldOnOk) return false;
    if (!dropClockOnWake) gates.mdssGdsc = 0x80000000u;
    if (rebuilt) *rebuilt = true;
    return true;
  }

  void beforeScanout()
  {
    ++beforeScanoutCalls;
    beforeScanoutOrder = ++orderSeq;
  }

  void interruptsOn()
  {
    ++interruptsOnCalls;
    interruptsOnOrder = ++orderSeq;
  }
};

void testPriorityAndSm8635Offsets()
{
  // Priority must be strictly below GPU's 100000u so DPU sleeps after GPU and wakes before GPU.
  CHECK(kPlatformActionPriority == 50000u);
  CHECK(kPlatformActionPriority < 100000u);

  // Verify SM8635 cliffs register addresses match DpuHw.h / DpuSurvey.h exactly.
  CHECK(kGccDispPage == 0x00127000ull);
  CHECK(kGccDispAhbOff == 0x004u);
  CHECK(kDispccPage == 0x0af08000ull);
  CHECK(kDispccPageSize == 0x2000u);
  CHECK(kDispccMdpOff == 0x00cu);
  CHECK(kDispccAhbOff == 0x0a4u);
  CHECK(kDispccGdscOff == 0x1000u);
  CHECK(kIntfWindowPage == 0x0ae35000ull);
  CHECK(kIntfWindowSize == 0x3000u);
  CHECK(kIntf0BaseOff == 0x0000u);
  CHECK(kIntf1BaseOff == 0x1000u);
  CHECK(kIntf2BaseOff == 0x2000u);
}

void testPolicyMatrix()
{
  // Exhaustive 32-case truth table for evaluatePolicy() including panelManaged (piano-dpu-panel != 0).
  for (unsigned bits = 0; bits < 32u; ++bits) {
    DisplayPolicy p{};
    p.internalKnown = (bits & 1u) != 0;
    p.internalOff = (bits & 2u) != 0;
    p.externalActive = (bits & 4u) != 0;
    p.panelAlreadyStopped = (bits & 8u) != 0;
    p.panelManaged = (bits & 16u) != 0;
    const PolicyAction act = evaluatePolicy(p);
    if (p.panelAlreadyStopped) {
      CHECK(act == PolicyAction::AlreadyStopped);
    } else if (p.panelManaged || p.externalActive || !p.internalKnown || !p.internalOff) {
      CHECK(act == PolicyAction::KeepRunning);
    } else {
      CHECK(act == PolicyAction::StopEngines);
    }
  }
}

void testPanelManagedGuardAndPanelWakeRecovery()
{
  // Bug #1 (#522): shouldArmSleepScanout() MUST return false whenever piano-dpu-panel != 0
  // (e.g. panel=1 light or panel=2 full cold), even when piano-dpu-sleep-scanout=1!
  CHECK(shouldArmSleepScanout(1u, 0u));
  CHECK(shouldArmSleepScanout(2u, 0u));
  CHECK(!shouldArmSleepScanout(0u, 0u));
  CHECK(!shouldArmSleepScanout(1u, 1u));
  CHECK(!shouldArmSleepScanout(1u, 2u));
  CHECK(!shouldArmSleepScanout(0u, 2u));

  // Belt-and-suspenders: even if runPreSleep() is somehow invoked with panelManaged=true while
  // panelSleep() hasn't finished yet (internalOff=true, panelAlreadyStopped=false), it MUST NOT
  // stop engines, touch GCC/DISP_CC/INTF MMIO, pause flips, run coldOff(), or set st.stopped!
  {
    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false,
                  /*panelAlreadyStopped=*/false, /*panelManaged=*/true};
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(pre.action == PolicyAction::KeepRunning);
    CHECK(!pre.stopped && !pre.coldOff && !pre.flipPaused && !st.stopped);
    CHECK(ops.gccReads == 0u && ops.dispccReads == 0u && ops.intfReads == 0u && ops.intfWrites == 0u);
    CHECK(ops.flipBeginCalls == 0u && ops.coldOffCalls == 0u);
  }

  // Defense-in-depth in panelWake(): classifyPanelWake() truth table.
  CHECK(classifyPanelWake(/*asleep=*/false, /*sleepScanoutStopped=*/false) == PanelWakeDecision::NotAsleep);
  CHECK(classifyPanelWake(/*asleep=*/true, /*sleepScanoutStopped=*/false) == PanelWakeDecision::NormalPanelWake);
  CHECK(classifyPanelWake(/*asleep=*/true, /*sleepScanoutStopped=*/true) == PanelWakeDecision::NormalPanelWake);
  CHECK(classifyPanelWake(/*asleep=*/false, /*sleepScanoutStopped=*/true) == PanelWakeDecision::RecoverSleepScanout);

  // Defense-in-depth Case A (exact #522 permanent black-screen trap):
  // sleepScanoutPreSleep() stopped scanout + coldOff -> early IOPlatformWakeAction coldOn() failed,
  // leaving st.stopped=true, gSleepScanoutStopped=true, quiesced=true, flips paused while gAsleep=false.
  // panelWake() MUST recover cleanly instead of aborting on `if (!gAsleep) return false;`!
  {
    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false,
                  /*panelAlreadyStopped=*/false, /*panelManaged=*/false};
    ops.coldOnOk = false;
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(pre.stopped && pre.coldOff && st.stopped && ops.quiesced && ops.irqGate.isSuppressed());
    bool gSleepScanoutStopped = st.stopped;
    const bool gAsleep = false;

    const PostResumeResult failedResume = runPostResume(ops, st);
    gSleepScanoutStopped = st.stopped;
    CHECK(failedResume.wasStopped && !failedResume.powered && !failedResume.flipResumed);
    CHECK(gSleepScanoutStopped && st.stopped && !gAsleep && ops.quiesced && ops.irqGate.isSuppressed());

    // First panelWake() recovery attempt while coldOn() still fails transiently -> preserves stopped state for retry.
    CHECK(classifyPanelWake(gAsleep, gSleepScanoutStopped) == PanelWakeDecision::RecoverSleepScanout);
    const PanelWakeRecoveryResult recFail = recoverSleepScanoutInPanelWake(ops, st, gSleepScanoutStopped);
    CHECK(recFail.attempted && !recFail.recovered && !recFail.staleFlagOnly);
    CHECK(gSleepScanoutStopped && st.stopped && ops.quiesced && ops.irqGate.isSuppressed());

    // Second panelWake() recovery attempt once power/MuyuThermal is ready -> recovers completely!
    ops.coldOnOk = true;
    CHECK(classifyPanelWake(gAsleep, gSleepScanoutStopped) == PanelWakeDecision::RecoverSleepScanout);
    const PanelWakeRecoveryResult recOk = recoverSleepScanoutInPanelWake(ops, st, gSleepScanoutStopped);
    CHECK(recOk.attempted && recOk.recovered && !recOk.staleFlagOnly);
    CHECK(!gSleepScanoutStopped && !st.stopped && !st.coldOff && st.stoppedMask == 0u);
    CHECK(!ops.quiesced && ops.intfTe[1] == 1u && ops.intfTe[2] == 1u);
    CHECK(!ops.irqGate.isSuppressed() && ops.spiEnabled && ops.topIntrEn == 0x14000000u);
    CHECK(panel::scanoutActive(gAsleep, false, false, gSleepScanoutStopped, false));
    CHECK(classifyPanelWake(gAsleep, gSleepScanoutStopped) == PanelWakeDecision::NotAsleep);
  }

  // Defense-in-depth Case B: stale gSleepScanoutStopped=true with st.stopped=false clears cleanly with 0 MMIO.
  {
    FakeSleepOps ops{};
    State st{};
    bool gSleepScanoutStopped = true;
    CHECK(classifyPanelWake(/*asleep=*/false, gSleepScanoutStopped) == PanelWakeDecision::RecoverSleepScanout);
    const PanelWakeRecoveryResult rec = recoverSleepScanoutInPanelWake(ops, st, gSleepScanoutStopped);
    CHECK(rec.attempted && rec.recovered && rec.staleFlagOnly && !gSleepScanoutStopped);
    CHECK(ops.gccReads == 0u && ops.dispccReads == 0u && ops.intfReads == 0u && ops.intfWrites == 0u);
    CHECK(ops.coldOnCalls == 0u && ops.flipEndCalls == 0u);
  }
}

void testSleepWakeFullCycleWithDekkerIrqGate()
{
  FakeSleepOps ops{};
  ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/false};
  State st{};

  const PreSleepResult pre = runPreSleep(ops, st);
  CHECK(pre.action == PolicyAction::StopEngines);
  CHECK(pre.stopped && pre.coldOff && pre.flipPaused);
  CHECK(st.stopped && st.coldOff && st.stoppedMask == 0x3u);
  CHECK(ops.flipBeginCalls == 1u && ops.flipEndCalls == 0u);
  CHECK(ops.irqGate.isSuppressed() && !ops.spiEnabled && ops.topIntrEn == 0u);
  CHECK(ops.quiesced);
  CHECK(ops.intfTe[1] == 0u && ops.intfTe[2] == 0u);
  CHECK(ops.coldOffCalls == 1u);

  // Spurious SPI 83 during s2idle while MDSS GDSC is collapsed MUST be blocked by DpuIrqGate!
  bool spiMasked = false;
  CHECK(!ops.irqGate.enterHandler([&](bool en) {
    spiMasked = !en;
    return true;
  }));
  CHECK(spiMasked && ops.irqGate.blockedHits() == 1u);

  // Post-resume: DRAM MM0 vote (beforeScanout) -> coldOn -> INTF1/2 start -> interruptsOn -> flipPanelEnd(false, true).
  const PostResumeResult post = runPostResume(ops, st);
  CHECK(post.wasStopped && post.powered && post.rebuilt && post.flipResumed);
  CHECK(post.intfOut.ok && post.intfOut.wroteMask == 0x3u);
  CHECK(!st.stopped && !st.coldOff && st.stoppedMask == 0u);
  CHECK(!ops.quiesced);
  CHECK(ops.intfTe[1] == 1u && ops.intfTe[2] == 1u);
  CHECK(ops.beforeScanoutCalls == 1u && ops.coldOnCalls == 1u && ops.interruptsOnCalls == 1u);
  CHECK(ops.flipEndCalls == 1u && !ops.lastFlipEndPaused && ops.lastFlipEndWoke);
  CHECK(!ops.irqGate.isSuppressed() && ops.spiEnabled && ops.topIntrEn == 0x14000000u);
  CHECK(ops.beforeScanoutOrder < ops.coldOnOrder);
  CHECK(ops.coldOnOrder < ops.intfStartOrder);
  CHECK(ops.intfStartOrder < ops.interruptsOnOrder);
  CHECK(ops.interruptsOnOrder < ops.flipEndOrder);

  // Second post-resume call is strictly idempotent (no double-wake).
  const PostResumeResult dup = runPostResume(ops, st);
  CHECK(!dup.wasStopped && ops.coldOnCalls == 1u && ops.flipEndCalls == 1u);
}

void testAlreadyAsleepIdempotency()
{
  // NativeGopDisplay::setPowerState(0) -> PianoDpuPanel(0) -> panelSleep() ALREADY ran before IOPlatformSleepAction.
  FakeSleepOps ops{};
  ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/true};
  ops.gates.mdssGdsc = 0x00000000u;  // MDSS GDSC already collapsed by panelSleep()!
  State st{};

  const PreSleepResult pre = runPreSleep(ops, st);
  CHECK(pre.action == PolicyAction::AlreadyStopped);
  CHECK(!pre.stopped && !pre.coldOff && !pre.flipPaused);
  CHECK(!st.stopped && !st.coldOff);
  CHECK(ops.flipBeginCalls == 0u && ops.flipEndCalls == 0u);
  CHECK(ops.intfWrites == 0u && ops.coldOffCalls == 0u);

  // IOPlatformWakeAction runs BEFORE NativeGopDisplay::setPowerState(1): MUST be a total NO-OP so panelWake()
  // and WakeBacklightGate remain in control with zero double-wake or backlight clobber!
  const PostResumeResult post = runPostResume(ops, st);
  CHECK(!post.wasStopped && !post.flipResumed);
  CHECK(ops.beforeScanoutCalls == 0u && ops.coldOnCalls == 0u && ops.intfWrites == 0u && ops.flipEndCalls == 0u);

  // Even when panelAlreadyStopped=true with unknown DisplayFollow state, still skips safely.
  ops.policy = {/*internalKnown=*/false, /*internalOff=*/false, /*externalActive=*/false, /*panelAlreadyStopped=*/true};
  const PreSleepResult pre2 = runPreSleep(ops, st);
  CHECK(pre2.action == PolicyAction::AlreadyStopped && ops.intfWrites == 0u);
}

void testExternalDpActiveProtection()
{
  // Case 1: INTF0 DP is already active when readPolicy() runs -> KeepRunning without pausing flips.
  {
    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/false};
    ops.intfTe[0] = 1u;
    ops.intfSt[0] = 1u;
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(pre.action == PolicyAction::KeepRunning);
    CHECK(!pre.stopped && !pre.flipPaused && !st.stopped);
    CHECK(ops.flipBeginCalls == 0u && ops.intfWrites == 0u && ops.coldOffCalls == 0u);
    CHECK(panel::scanoutActive(false, false, false, false, true));
  }

  // Case 2: External DP activates in the narrow race window between readPolicy() and flipPanelBegin() ->
  // runPreSleep() catches it, unwinds flipPanelEnd(false, false), re-enables SPI 83, and keeps MDSS running!
  {
    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/false};
    ops.lateExternalRace = true;
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(pre.action == PolicyAction::KeepRunning && pre.externalLateRace);
    CHECK(!pre.stopped && !pre.flipPaused && !st.stopped);
    CHECK(ops.flipBeginCalls == 1u && ops.flipEndCalls == 1u && !ops.lastFlipEndPaused);
    CHECK(!ops.irqGate.isSuppressed() && ops.spiEnabled);
    CHECK(ops.intfWrites == 0u && ops.coldOffCalls == 0u);
  }
}

void testStopRollbackAndColdWakeFailure()
{
  // Case 1: INTF fails stillness confirm -> rolls back INTF1/2 TE to 1 and unpauses flips cleanly.
  {
    FakeSleepOps ops{};
    ops.policy = {true, true, false, false};
    ops.stallOnStop = true;
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(!pre.stopped && !pre.intfOut.ok && !st.stopped);
    CHECK(ops.intfTe[1] == 1u && ops.intfTe[2] == 1u);
    CHECK(ops.flipBeginCalls == 1u && ops.flipEndCalls == 1u && !ops.lastFlipEndPaused);
    CHECK(!ops.irqGate.isSuppressed() && ops.spiEnabled);
    CHECK(ops.coldOffCalls == 0u);
  }

  // Case 2 (#492 Blocker 3): coldOn() fails on resume -> MUST keep quiesced=true, st.stopped=true,
  // scanout=false, flips paused, and SPI 83 suppressed (no unclocked MMIO, no setQuiesced(false)!).
  {
    FakeSleepOps ops{};
    ops.policy = {true, true, false, false};
    ops.coldOnOk = false;
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(pre.stopped && pre.coldOff && ops.irqGate.isSuppressed());
    CHECK(ops.quiesced && ops.setQuiescedTrueCalls == 1u && ops.setQuiescedFalseCalls == 0u);

    const unsigned dispccBeforeResume = ops.dispccReads;
    const PostResumeResult post = runPostResume(ops, st);
    CHECK(post.wasStopped && !post.powered && !post.flipResumed);
    CHECK(st.stopped && st.coldOff && st.stoppedMask == 0x3u);
    CHECK(ops.quiesced && ops.setQuiescedFalseCalls == 0u);
    CHECK(!panel::scanoutActive(false, false, false, st.stopped, false));
    CHECK(ops.dispccReads == dispccBeforeResume);  // zero DISP_CC reads after coldOn() failed!
    CHECK(ops.flipEndCalls == 1u && ops.lastFlipEndPaused && !ops.lastFlipEndWoke);
    CHECK(ops.irqGate.isSuppressed() && !ops.spiEnabled);
    CHECK(ops.interruptsOnCalls == 0u);

    // Subsequent pre-sleep while still stopped/unpowered MUST be an AlreadyStopped no-op with 0 MMIO
    // and MUST preserve st.stopped=true, quiesced=true, and suppressed SPI 83!
    const unsigned gccBefore = ops.gccReads, dispccBefore = ops.dispccReads, intfWBefore = ops.intfWrites;
    const PreSleepResult pre2 = runPreSleep(ops, st);
    CHECK(pre2.action == PolicyAction::AlreadyStopped && pre2.stopped && st.stopped);
    CHECK(ops.gccReads == gccBefore && ops.dispccReads == dispccBefore && ops.intfWrites == intfWBefore);
    CHECK(ops.quiesced && ops.irqGate.isSuppressed());

    // If power later recovers, a subsequent post-resume retries coldOn() and restores scanout cleanly!
    ops.coldOnOk = true;
    const PostResumeResult postRecover = runPostResume(ops, st);
    CHECK(postRecover.wasStopped && postRecover.powered && postRecover.rebuilt && postRecover.flipResumed);
    CHECK(!st.stopped && !st.coldOff && !ops.quiesced && ops.setQuiescedFalseCalls == 1u);
    CHECK(panel::scanoutActive(false, false, false, st.stopped, false));
    CHECK(!ops.irqGate.isSuppressed() && ops.spiEnabled && ops.interruptsOnCalls == 1u);
  }

  // Case 3 (#492 Blocker 3): coldOn() returns true, but clockOpen() fails (dropClockOnWake=true) ->
  // MUST ALSO keep quiesced=true, st.stopped=true, scanout=false, and flips paused!
  {
    FakeSleepOps ops{};
    ops.policy = {true, true, false, false};
    ops.coldOnOk = true;
    ops.dropClockOnWake = true;
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(pre.stopped && pre.coldOff && ops.quiesced);

    const PostResumeResult post = runPostResume(ops, st);
    CHECK(post.wasStopped && !post.powered && !post.flipResumed);
    CHECK(st.stopped && st.coldOff && ops.quiesced && ops.setQuiescedFalseCalls == 0u);
    CHECK(!panel::scanoutActive(false, false, false, st.stopped, false));
    CHECK(ops.irqGate.isSuppressed() && !ops.spiEnabled);
  }
}

void testZeroDispccReadsWhenClockOffOrAlreadyStopped()
{
  // Blocker 2a: GCC_DISP_AHB off/unusable -> probeClockGateOpen() and runPreSleep() MUST do
  // ZERO DISP_CC reads and ZERO INTF reads/writes!
  const uint32_t badGccVals[] = {0x80000000u, 0x80000002u, 0x80000001u, 0xffffffffu};
  for (uint32_t badGcc : badGccVals) {
    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/false};
    ops.gates.gccDispAhb = badGcc;
    ops.gates.mdssGdsc = 0x00000000u;
    State st{};

    const char *why = nullptr;
    CHECK(!ops.clockOpen(&why));
    CHECK(why && strcmp(why, "gcc-disp-ahb") == 0);
    CHECK(ops.gccReads == 1u && ops.dispccReads == 0u && ops.intfReads == 0u);

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(ops.readPolicyCalls == 1u);
    CHECK(!pre.stopped && !pre.intfOut.ok && !st.stopped);
    CHECK(ops.dispccReads == 0u);
    CHECK(ops.intfReads == 0u && ops.intfWrites == 0u);
    CHECK(ops.coldOffCalls == 0u);
    CHECK(!ops.irqGate.isSuppressed() && ops.spiEnabled);
  }

  // Blocker 2b: panelAlreadyStopped == true (normal s2idle entry after panelSleep() collapsed MDSS/MMCX) ->
  // readPolicy() & runPreSleep() MUST do ZERO GCC reads, ZERO DISP_CC reads, ZERO INTF reads/writes,
  // and only a single readPolicy() call!
  {
    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/true};
    ops.gates.gccDispAhb = 0x80000000u;
    ops.gates.mdssGdsc = 0x00000000u;
    State st{};

    const PreSleepResult pre = runPreSleep(ops, st);
    CHECK(pre.action == PolicyAction::AlreadyStopped);
    CHECK(pre.policy.panelAlreadyStopped && pre.policy.internalKnown && pre.policy.internalOff);
    CHECK(ops.readPolicyCalls == 1u);
    CHECK(ops.gccReads == 0u && ops.dispccReads == 0u && ops.intfReads == 0u && ops.intfWrites == 0u);
    CHECK(ops.flipBeginCalls == 0u && ops.coldOffCalls == 0u && !st.stopped);
  }
}

void testConcurrentPanelSleepAndPreSleepSerialization()
{
  // Blocker 3a: panelSleep() worker enters PowerGate first (taking ~15ms to collapse MDSS and set
  // gAsleep/gEnginesStopped/gColdActiveSleep); IOPlatformSleepAction (sleepScanoutPreSleep) arrives
  // mid-panelSleep(), MUST block on PowerGate until panelSleep() publishes asleep state, and then
  // see AlreadyStopped with ZERO overlap, ZERO DISP_CC reads, ZERO INTF writes, ZERO coldOff calls!
  for (int iter = 0; iter < 4; ++iter) {
    std::mutex mtx;
    std::condition_variable cv;
    PowerGateState gate{};
    std::atomic<int> inCritical{0};
    std::atomic<int> maxOverlap{0};
    std::atomic<bool> panelEntered{false};

    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/false};
    State st{};
    PreSleepResult preRes{};

    auto enterGate = [&]() {
      std::unique_lock<std::mutex> lk(mtx, std::defer_lock);
      enterPowerGate(
          gate,
          [&]() { lk.lock(); },
          [&]() { lk.unlock(); },
          [&]() { cv.wait(lk); });
    };
    auto leaveGate = [&]() {
      leavePowerGate(
          gate,
          [&]() { mtx.lock(); },
          [&]() { mtx.unlock(); },
          [&]() { cv.notify_all(); });
    };

    std::thread panelWorker([&]() {
      enterGate();
      const int cur = inCritical.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (cur > maxOverlap.load()) maxOverlap.store(cur);
      panelEntered.store(true, std::memory_order_release);
      // Simulate ~15 ms panelSleep() collapsing MDSS/MMCX before updating gSleepFlags.
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      ops.gates.gccDispAhb = 0x80000000u;
      ops.gates.mdssGdsc = 0x00000000u;
      ops.policy.panelAlreadyStopped = true;
      inCritical.fetch_sub(1, std::memory_order_acq_rel);
      leaveGate();
    });

    while (!panelEntered.load(std::memory_order_acquire))
      std::this_thread::yield();

    std::thread platformSleep([&]() {
      enterGate();
      const int cur = inCritical.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (cur > maxOverlap.load()) maxOverlap.store(cur);
      preRes = runPreSleep(ops, st);
      inCritical.fetch_sub(1, std::memory_order_acq_rel);
      leaveGate();
    });

    panelWorker.join();
    platformSleep.join();

    CHECK(maxOverlap.load() == 1);
    CHECK(gate.contentions >= 1u);
    CHECK(!gate.busy);
    CHECK(preRes.action == PolicyAction::AlreadyStopped);
    CHECK(!preRes.stopped && !st.stopped);
    CHECK(ops.gccReads == 0u && ops.dispccReads == 0u && ops.intfReads == 0u && ops.intfWrites == 0u);
    CHECK(ops.flipBeginCalls == 0u && ops.coldOffCalls == 0u);
  }

  // Blocker 3b: Reverse ordering — IOPlatformSleepAction (sleepScanoutPreSleep) enters PowerGate first
  // and stops scanout (setting sleepScanoutStopped=true); panelSleep() arrives mid-flight, MUST block
  // until pre-sleep completes, then observe sleepScanoutStopped==true and abort with 0 MMIO writes
  // (classifying as SleepReply::kNotReady so NativeGopDisplay keeps fPanelNeedsWake=false)!
  {
    std::mutex mtx;
    std::condition_variable cv;
    PowerGateState gate{};
    std::atomic<int> inCritical{0};
    std::atomic<int> maxOverlap{0};
    std::atomic<bool> preSleepEntered{false};

    FakeSleepOps ops{};
    ops.policy = {/*internalKnown=*/true, /*internalOff=*/true, /*externalActive=*/false, /*panelAlreadyStopped=*/false};
    State st{};
    bool sleepScanoutStopped = false;
    bool panelSleepDidMmio = false;
    panel::SleepReply panelReply = panel::SleepReply::kOk;

    auto enterGate = [&]() {
      std::unique_lock<std::mutex> lk(mtx, std::defer_lock);
      enterPowerGate(
          gate,
          [&]() { lk.lock(); },
          [&]() { lk.unlock(); },
          [&]() { cv.wait(lk); });
    };
    auto leaveGate = [&]() {
      leavePowerGate(
          gate,
          [&]() { mtx.lock(); },
          [&]() { mtx.unlock(); },
          [&]() { cv.notify_all(); });
    };

    std::thread platformSleep([&]() {
      enterGate();
      const int cur = inCritical.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (cur > maxOverlap.load()) maxOverlap.store(cur);
      preSleepEntered.store(true, std::memory_order_release);
      std::this_thread::sleep_for(std::chrono::milliseconds(15));
      const PreSleepResult pre = runPreSleep(ops, st);
      CHECK(pre.stopped && pre.coldOff && st.stopped);
      sleepScanoutStopped = st.stopped;
      inCritical.fetch_sub(1, std::memory_order_acq_rel);
      leaveGate();
    });

    while (!preSleepEntered.load(std::memory_order_acquire))
      std::this_thread::yield();

    std::thread panelWorker([&]() {
      enterGate();
      const int cur = inCritical.fetch_add(1, std::memory_order_acq_rel) + 1;
      if (cur > maxOverlap.load()) maxOverlap.store(cur);
      bool ok = false;
      if (!sleepScanoutStopped) {
        panelSleepDidMmio = true;
        ok = true;
      }
      panelReply = panel::classifySleepReply(ok, /*asleep=*/false, /*broken=*/false, /*busy=*/false);
      inCritical.fetch_sub(1, std::memory_order_acq_rel);
      leaveGate();
    });

    platformSleep.join();
    panelWorker.join();

    CHECK(maxOverlap.load() == 1);
    CHECK(gate.contentions >= 1u && !gate.busy);
    CHECK(sleepScanoutStopped && st.stopped);
    CHECK(!panelSleepDidMmio);
    CHECK(panelReply == panel::SleepReply::kNotReady);
  }
}

}  // namespace

int main()
{
  testPriorityAndSm8635Offsets();
  testPolicyMatrix();
  testPanelManagedGuardAndPanelWakeRecovery();
  testSleepWakeFullCycleWithDekkerIrqGate();
  testAlreadyAsleepIdempotency();
  testExternalDpActiveProtection();
  testStopRollbackAndColdWakeFailure();
  testZeroDispccReadsWhenClockOffOrAlreadyStopped();
  testConcurrentPanelSleepAndPreSleepSerialization();
  if (gFailures) {
    fprintf(stderr, "DpuSleepScanout host tests FAILED: %d/%d checks failed\n", gFailures, gChecks);
    return 1;
  }
  printf("DpuSleepScanout host tests: ALL PASSED (%d checks)\n", gChecks);
  return 0;
}
