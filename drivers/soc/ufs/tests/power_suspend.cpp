// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for RootPower.h suspend/resume IRQ gating, abort-path rollback,
// and unclocked MMIO entry guards (hostInterrupt / native_ufs_dme_get).
#include <cassert>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "UfsAsyncQueue.h"
#include "UfsReset.h"

namespace {

using IOReturn = int;
using IOLock = int;
constexpr IOReturn kIOReturnSuccess = 0;
constexpr IOReturn kIOReturnError = -1;
constexpr uint32_t kUfsHibern8Status = kUfsIrqHibern8;
constexpr uint32_t kUfsFatalStatus = kUfsIrqFatal;

enum class Event : uint8_t {
  IrqDisable,
  IrqEnable,
  IeMask,
  IeEnable,
  GateClocks,
  RestoreClocks,
  LinkRestore,
  ColdRebuild,
  DmeHibern8Enter,
  DmeHibern8Exit,
  DisarmTimeout,
  WaitTimeoutQuiesced,
  Nop,
  ClearProbeQuarantine,
  PolledFallback,
  Panic,
};

struct MockState {
  std::vector<Event> events;
  std::vector<bool> nopWasIrq;
  uint32_t regs[0x100 / 4] = {};
  uint64_t nowUs = 1000;
  bool clocksUp = true;
  bool gdscCollapsed = false;
  bool phyResetPending = false;
  bool lastColdPhy = false;
  bool irqModeActive = true;
  bool failIrqDisable = false;
  bool failIrqEnable = false;
  bool failGateClocks = false;
  bool gateFailLeavesClocksDown = false;
  bool failRestoreClocks = false;
  bool failHibern8Enter = false;
  bool failSync = false;
  bool failDrain = false;
  bool wipeIeOnResume = false;
  bool failIeReadbackOnce = false;
  bool failIrqNopOnce = false;
  bool failIrqNopAlways = false;
  bool failPolledNopAfterFallback = false;
  bool stuckDbOnIrqNopFail = false;
  bool hcRetained = true;
  bool panicked = false;
  bool held = false;
  bool qosPaused = false;
  bool ah8Monitored = false;
  bool ah8Enabled = false;
  int storeModeVal = 2;
  uint32_t txFsm = 2;  // 2 = active, 1 = HIBERN8
  uint32_t ahitReadbackOverride = 0xffffffffU;
  uint32_t ieReadbackOverride = 0xffffffffU;
  uint32_t ieHwWriteMask = 0xffffffffU;  // simulates RO-0 optional bits (e.g. bits 16..18 on legacy SDB)
  unsigned mmioReadsWhileUnclocked = 0;
  unsigned mmioWritesWhileUnclocked = 0;
  unsigned gicSpiDisablesFromIsr = 0;
  bool gicSpiEnabled = true;
  bool observedClockBlockedAtIrqDisable = false;
  uint32_t observedIeAtIrqDisable = 0xffffffffU;
  uint32_t observedIeAtGateClocks = 0xffffffffU;
  uint32_t observedIeAtDmeExit = 0xffffffffU;
  bool observedClockBlockedAtIrqEnable = false;
  bool simulateRacingIsrDuringDisable = false;
  bool resumeOwnerActive = false;
  unsigned resumeOwnerSetCount = 0;
  unsigned resumeOwnerClearCount = 0;
  unsigned wbRestoreCalls = 0;
  bool observedClockBlockedAtWbRestore = true;
  bool observedHeldAtWbRestore = false;
  std::string lastPanic;

  void reset () { *this = MockState {}; }
};

MockState gMock;

struct MockSlot {
  unsigned index = 0;
};
struct MockSlotPool {
  bool idle = true;
  bool isIdle () const { return idle; }
};
struct MockHost {
  bool ready = true;
  bool poisoned = false;
  uintptr_t hc = 1;
  IOLock *lock = nullptr;
};

MockHost gHost;
MockSlotPool gSlotPool;
IOLock *gSlotLock = nullptr;
void *gSlotWaitHead = nullptr;
bool gHostHeld = false;
bool gHostPanic = false;
uint64_t gHoldWaits = 0;
uint64_t gStoreRegionBlocks = 1024;

uint64_t mach_absolute_time () { return gMock.nowUs; }
uint64_t hostPowerMicros (uint64_t ticks) { return ticks; }
void IOSleep (uint32_t ms) { gMock.nowUs += uint64_t (ms) * 1000ULL; }
void IOLockLock (IOLock *) {}
void IOLockUnlock (IOLock *) {}
void IOLockWakeup (IOLock *, void *, bool) {}

void hostPowerLog (const char *, ...) {}
void hostPowerPanic (const char *text)
{
  gMock.panicked = true;
  gMock.lastPanic = text ? text : "";
  gMock.events.push_back (Event::Panic);
}

uint32_t read32 (uintptr_t, unsigned offset)
{
  if (!gMock.clocksUp) ++gMock.mmioReadsWhileUnclocked;
  assert (offset < sizeof (gMock.regs));
  return gMock.regs[offset >> 2];
}
void hostWrite (unsigned offset, uint32_t value)
{
  if (!gMock.clocksUp) ++gMock.mmioWritesWhileUnclocked;
  assert (offset < sizeof (gMock.regs));
  if (offset == 0x20) {
    gMock.regs[offset >> 2] &= ~value;  // W1C
    return;
  }
  if (offset == 0x18 && gMock.ahitReadbackOverride != 0xffffffffU) {
    gMock.regs[offset >> 2] = gMock.ahitReadbackOverride;
    return;
  }
  if (offset == 0x24) {
    if (gMock.ieReadbackOverride != 0xffffffffU) {
      gMock.regs[offset >> 2] = gMock.ieReadbackOverride;
      return;
    }
    gMock.regs[offset >> 2] = value & gMock.ieHwWriteMask;
    return;
  }
  gMock.regs[offset >> 2] = value;
}

uint32_t hostOutstandingMask () { return gSlotPool.idle ? 0U : 1U; }
uint32_t hostFatalStatusMask () { return kUfsFatalStatus; }
int storeMode () { return gMock.storeModeVal; }
MockSlot ufsSlot (unsigned i) { return { i }; }
IOReturn hostSyncOn (MockSlot) { return gMock.failSync ? kIOReturnError : kIOReturnSuccess; }
void hostCpuQosQuiesce () { gMock.qosPaused = true; }
void hostCpuQosResume () { gMock.qosPaused = false; }
void hostAsyncDisarmTimeout () { gMock.events.push_back (Event::DisarmTimeout); }
void hostAsyncWaitTimeoutQuiesced () { gMock.events.push_back (Event::WaitTimeoutQuiesced); }
bool hostAsyncRecovering () { return false; }
bool hostAsyncPoisoned () { return false; }
bool hostAh8MonitorEnabled () { return gMock.ah8Monitored; }
void hostAutoHibern8Notify (bool on) { gMock.ah8Enabled = on; }

bool hostLinkCommand (uint32_t cmd, uint32_t arg1, const char **why)
{
  assert (gMock.clocksUp);
  if (cmd == 0x01 && arg1 == 0x00410000U) {
    gMock.regs[0x9c >> 2] = gMock.txFsm;
    return true;
  }
  if (cmd == 0x17) {
    gMock.events.push_back (Event::DmeHibern8Enter);
    if (gMock.failHibern8Enter) {
      if (why) *why = "simulated DME_HIBERNATE_ENTER failure";
      return false;
    }
    gMock.txFsm = 1;
    return true;
  }
  if (cmd == 0x18) {
    gMock.observedIeAtDmeExit = gMock.regs[0x24 >> 2];
    gMock.events.push_back (Event::DmeHibern8Exit);
    gMock.txFsm = 2;
    return true;
  }
  if (why) *why = "unexpected UIC cmd";
  return false;
}

bool hostPowerIrqMasked (void);
bool hostPowerClocksUp (void);
extern bool gPanicClockBlocked;

IOReturn hostNop ()
{
  assert (gMock.clocksUp);
  const bool inIrqMode = gMock.irqModeActive && !hostPowerIrqMasked ();
  gMock.events.push_back (Event::Nop);
  gMock.nopWasIrq.push_back (inIrqMode);
  if (inIrqMode) {
    if (!ufsIrqReadbackValid (gMock.regs[0x24 >> 2], gMock.ah8Enabled)) {
      // Missing required IE bits would hang IRQ delivery!
      gHost.poisoned = true;
      gHost.ready = false;
      return kIOReturnError;
    }
    if (gMock.failIrqNopOnce || gMock.failIrqNopAlways) {
      gMock.failIrqNopOnce = false;
      gHost.poisoned = true;
      gHost.ready = false;
      if (gMock.stuckDbOnIrqNopFail) gMock.regs[0x58 >> 2] = 1U;
      return kIOReturnError;
    }
  } else if (gMock.failPolledNopAfterFallback && !gMock.irqModeActive) {
    return kIOReturnError;
  }
  return kIOReturnSuccess;
}

bool hostPowerSetIrqEnabled (bool on)
{
  gMock.events.push_back (on ? Event::IrqEnable : Event::IrqDisable);
  if (!on) {
    gMock.observedClockBlockedAtIrqDisable = gPanicClockBlocked;
    gMock.observedIeAtIrqDisable = gMock.regs[0x24 >> 2];
    if (gMock.simulateRacingIsrDuringDisable) {
      // Simulate a racing ISR/HW event touching IE or latching non-fatal IS right before GIC disable finishes.
      gMock.regs[0x24 >> 2] = kUfsIrqEnableMask;
      gMock.regs[0x20 >> 2] |= kUfsIrqUtrcs;
    }
    if (gMock.failIrqDisable) return false;
    gMock.gicSpiEnabled = false;
    return true;
  }
  gMock.observedClockBlockedAtIrqEnable = gPanicClockBlocked;
  if (gMock.failIrqEnable) return false;
  gMock.gicSpiEnabled = true;
  return true;
}

bool hostPowerIrqModeActive () { return gMock.irqModeActive; }

void hostPowerMaskIrqController ()
{
  if (!gMock.clocksUp) return;
  gMock.events.push_back (Event::IeMask);
  hostWrite (0x24, 0);
  const uint32_t stale = read32 (gHost.hc, 0x20) & kUfsIrqNonFatalMask;
  if (stale) hostWrite (0x20, stale);
  (void) read32 (gHost.hc, 0x24);
}

bool hostPowerEnableIrqController (uint32_t *expectedOut, uint32_t *readbackOut)
{
  if (expectedOut) *expectedOut = 0;
  if (readbackOut) *readbackOut = 0;
  if (!gMock.irqModeActive) return true;
  gMock.events.push_back (Event::IeEnable);
  const bool ah8Active = gMock.ah8Enabled;
  const uint32_t expected = kUfsIrqEnableMask | (ah8Active ? kUfsIrqHibern8 : 0U);
  const uint32_t isRaw = read32 (gHost.hc, 0x20);
  if (isRaw & kUfsIrqFatal) {
    hostWrite (0x24, 0);
    if (expectedOut) *expectedOut = expected;
    if (readbackOut) *readbackOut = 0U;
    return false;
  }
  hostWrite (0x4c, 0);
  const uint32_t stale = isRaw & kUfsIrqNonFatalMask;
  if (stale) hostWrite (0x20, stale);
  if (gMock.failIeReadbackOnce) {
    gMock.failIeReadbackOnce = false;
    gMock.regs[0x24 >> 2] = 0;
  } else {
    hostWrite (0x24, expected);
  }
  const uint32_t back = read32 (gHost.hc, 0x24);
  if (expectedOut) *expectedOut = expected;
  if (readbackOut) *readbackOut = back;
  return ufsIrqReadbackValid (back, ah8Active);
}

void hostPowerClearProbeQuarantine ()
{
  gMock.events.push_back (Event::ClearProbeQuarantine);
  gHost.poisoned = false;
  gHost.ready = true;
}

void hostPowerFallbackToPolled (const char *)
{
  gMock.events.push_back (Event::PolledFallback);
  gMock.irqModeActive = false;
  gMock.gicSpiEnabled = false;
  hostWrite (0x24, 0);
  const uint32_t stale = read32 (gHost.hc, 0x20) & kUfsIrqNonFatalMask;
  if (stale) hostWrite (0x20, stale);
  gHost.poisoned = false;
  gHost.ready = true;
}

bool hostPowerGateClocks (const char **why, uint32_t *gatedCount)
{
  gMock.observedIeAtGateClocks = gMock.regs[0x24 >> 2];
  gMock.events.push_back (Event::GateClocks);
  if (gMock.failGateClocks) {
    if (why) *why = "simulated clock gate failure";
    gMock.clocksUp = !gMock.gateFailLeavesClocksDown;
    *gatedCount = 0;
    return false;
  }
  gMock.clocksUp = false;
  *gatedCount = 9;
  return true;
}

bool hostPowerRestoreClocks (const char **why)
{
  gMock.events.push_back (Event::RestoreClocks);
  if (gMock.failRestoreClocks) {
    if (why) *why = "simulated clock restore failure";
    return false;
  }
  gMock.clocksUp = true;
  if (gMock.wipeIeOnResume) {
    gMock.regs[0x24 >> 2] = 0;
  }
  if (!gMock.hcRetained) {
    gMock.regs[0x34 >> 2] = 0;
  }
  return true;
}

bool hostPowerClocksUp () { return gMock.clocksUp; }
bool hostPowerGdscCollapsed () { return gMock.gdscCollapsed; }
bool hostPowerPhyResetPending () { return gMock.phyResetPending; }
void hostPowerClearPhyReset () { gMock.phyResetPending = false; }
void hostPowerSetResumeOwner (bool on)
{
  gMock.resumeOwnerActive = on;
  if (on) ++gMock.resumeOwnerSetCount;
  else ++gMock.resumeOwnerClearCount;
}
void hostRestoreWriteBooster ()
{
  ++gMock.wbRestoreCalls;
  gMock.observedClockBlockedAtWbRestore = gPanicClockBlocked;
  gMock.observedHeldAtWbRestore = gHostHeld;
}

bool hostColdRebuild (const char *, bool coldPhy, unsigned *attempts)
{
  assert (gMock.clocksUp);
  gMock.lastColdPhy = coldPhy;
  gMock.events.push_back (Event::ColdRebuild);
  gMock.txFsm = 2;
  gMock.regs[0x20 >> 2] = 0;
  gMock.regs[0x34 >> 2] = 1;
  gMock.regs[0x58 >> 2] = 0;
  gMock.regs[0x24 >> 2] = (gMock.irqModeActive && !hostPowerIrqMasked ()) ? kUfsIrqEnableMask : 0U;
  gHost.poisoned = false;
  gHost.ready = true;
  if (attempts) *attempts = 1;
  return true;
}

#include "RootPower.h"

void initHealthyController ()
{
  gMock.reset ();
  gHost = MockHost {};
  gSlotPool = MockSlotPool {};
  gHostHeld = false;
  gHostPanic = false;
  gHoldWaits = 0;
  gPower = UfsPowerStatus {};
  gPanicClockBlocked = false;
  gPowerIrqActive = 0;
  gPowerVeto = nullptr;
  gMock.regs[0x24 >> 2] = kUfsIrqEnableMask;  // IE
  gMock.regs[0x34 >> 2] = 1U;           // HCE
  gMock.regs[0x50 >> 2] = 0x10000000U;  // UTRLBA
  gMock.regs[0x54 >> 2] = 0U;           // UTRLBAU
  gMock.regs[0x60 >> 2] = 1U;           // UTRLRSR
}

int indexOf (Event e, size_t start = 0)
{
  for (size_t i = start; i < gMock.events.size (); ++i) {
    if (gMock.events[i] == e) return static_cast<int> (i);
  }
  return -1;
}

// 1. Suspend disables IRQ strictly before gating clocks; resume restores clocks and link before enabling IRQ.
void testSuspendResumeIrqOrdering ()
{
  initHealthyController ();
  assert (hostSuspend ());
  assert (gPower.state == UfsPower::Suspended);
  assert (gPower.irqDisabled);
  assert (gPanicClockBlocked);
  assert (!gMock.clocksUp);
  assert (gMock.mmioReadsWhileUnclocked == 0);
  assert (gMock.mmioWritesWhileUnclocked == 0);

  const int idxEnter = indexOf (Event::DmeHibern8Enter);
  const int idxMask1 = indexOf (Event::IeMask);
  const int idxDis = indexOf (Event::IrqDisable);
  const int idxMask2 = indexOf (Event::IeMask, static_cast<size_t> (idxDis));
  const int idxGate = indexOf (Event::GateClocks);
  assert (idxEnter >= 0 && idxMask1 > idxEnter && idxDis > idxMask1 && idxMask2 > idxDis && idxGate > idxMask2);
  assert (!gMock.observedClockBlockedAtIrqDisable);
  assert (gMock.observedIeAtIrqDisable == 0U);
  assert (gMock.observedIeAtGateClocks == 0U);

  // While suspended, interrupt entry guard and MMIO guard must both reject access.
  assert (!hostPowerClocksUp ());
  assert (!hostPowerCanTouchMmio ());
  assert (!hostPowerInterruptEnter ());
  assert (hostPowerIrqActiveZero ());

  gMock.events.clear ();
  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (!gPanicClockBlocked);
  assert (gMock.clocksUp);
  assert (!gHostHeld);
  assert (gMock.mmioReadsWhileUnclocked == 0);
  assert (gMock.mmioWritesWhileUnclocked == 0);

  const int idxRestore = indexOf (Event::RestoreClocks);
  const int idxResumeMask = indexOf (Event::IeMask);
  const int idxExit = indexOf (Event::DmeHibern8Exit);
  const int idxNop = indexOf (Event::Nop);
  const int idxIe = indexOf (Event::IeEnable);
  const int idxEn = indexOf (Event::IrqEnable);
  assert (idxRestore >= 0 && idxResumeMask > idxRestore && idxExit > idxResumeMask && idxNop > idxExit &&
          idxIe > idxNop && idxEn > idxIe);
  assert (gMock.observedIeAtDmeExit == 0U);
  assert (!gMock.observedClockBlockedAtIrqEnable);
}

// 2. Cold rebuild resume path (lost HC sentinel) still keeps IRQ masked through rebuild, then enables after.
void testColdRebuildResumeEnablesIrqLast ()
{
  initHealthyController ();
  gMock.gdscCollapsed = true;
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.hcRetained = false;

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (!gPanicClockBlocked);
  const int idxRestore = indexOf (Event::RestoreClocks);
  const int idxCold = indexOf (Event::ColdRebuild);
  const int idxEn = indexOf (Event::IrqEnable);
  assert (idxRestore >= 0 && idxCold > idxRestore && idxEn > idxCold);
  assert (gMock.mmioReadsWhileUnclocked == 0);
  assert (gMock.mmioWritesWhileUnclocked == 0);
}

// 3. Abort when hostPowerGateClocks() fails with clocks still up: IRQ must be re-enabled and link restored.
void testGateFailureRollbackReenablesIrq ()
{
  initHealthyController ();
  gMock.failGateClocks = true;
  gMock.gateFailLeavesClocksDown = false;

  assert (!hostSuspend ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (!gPanicClockBlocked);
  assert (!gHostHeld);
  assert (!gMock.panicked);

  const int idxDis = indexOf (Event::IrqDisable);
  const int idxGate = indexOf (Event::GateClocks);
  const int idxExit = indexOf (Event::DmeHibern8Exit);
  const int idxNop = indexOf (Event::Nop);
  const int idxEn = indexOf (Event::IrqEnable);
  assert (idxDis >= 0 && idxGate > idxDis && idxExit > idxGate && idxNop > idxExit && idxEn > idxNop);
}

// 4. Abort when hostPowerSetIrqEnabled(false) fails: clocks must NEVER be gated, IRQ restored defensively.
void testIrqDisableFailureSkipsClockGate ()
{
  initHealthyController ();
  gMock.failIrqDisable = true;

  assert (!hostSuspend ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (!gPanicClockBlocked);
  assert (!gHostHeld);
  assert (gMock.clocksUp);
  assert (indexOf (Event::GateClocks) < 0);
  assert (indexOf (Event::IrqEnable) >= 0);
  assert (indexOf (Event::DmeHibern8Exit) >= 0);
}

// 5. Unrecoverable clock rollback failure panics with IRQ left masked (no unclocked IRQ SError).
void testGateRollbackDownPanicsWithIrqMasked ()
{
  initHealthyController ();
  gMock.failGateClocks = true;
  gMock.gateFailLeavesClocksDown = true;

  assert (!hostSuspend ());
  assert (gMock.panicked);
  assert (gPower.state == UfsPower::Failed);
  assert (gPower.irqDisabled);
  assert (indexOf (Event::IrqEnable) < 0);
  assert (gMock.mmioReadsWhileUnclocked == 0);
  assert (gMock.mmioWritesWhileUnclocked == 0);
}

// 6. Early aborts (veto, sync failure, Hibern8 enter failure) never leave IRQ masked or clock block armed.
void testEarlyAbortsNeverMaskIrq ()
{
  // Veto
  initHealthyController ();
  gPowerVeto = "Data store not synced";
  assert (!hostSuspend ());
  assert (indexOf (Event::IrqDisable) < 0);
  assert (!gPower.irqDisabled && !gPanicClockBlocked && !gHostHeld);

  // Sync failure
  initHealthyController ();
  gMock.failSync = true;
  assert (!hostSuspend ());
  assert (indexOf (Event::IrqDisable) < 0);
  assert (!gPower.irqDisabled && !gPanicClockBlocked && !gHostHeld);

  // Hibern8 enter failure
  initHealthyController ();
  gMock.failHibern8Enter = true;
  assert (!hostSuspend ());
  assert (indexOf (Event::IrqDisable) < 0);
  assert (!gPower.irqDisabled && !gPanicClockBlocked && !gHostHeld);
}

// 7. Unclocked guards matching NativeUfs.cpp hostInterrupt() and native_ufs_dme_get().
static unsigned gMockIrqDispatches = 0;
void mockHostInterrupt ()
{
  if (!hostPowerClocksUp ()) {
    __atomic_fetch_add (&gPower.spuriousBlockedIrqs, 1U, __ATOMIC_RELAXED);
    gMock.gicSpiEnabled = false;
    ++gMock.gicSpiDisablesFromIsr;
    return;
  }
  if (!hostPowerInterruptEnter ()) {
    __atomic_fetch_add (&gPower.spuriousBlockedIrqs, 1U, __ATOMIC_RELAXED);
    gMock.gicSpiEnabled = false;
    ++gMock.gicSpiDisablesFromIsr;
    return;
  }
  ++gMockIrqDispatches;
  hostPowerInterruptLeave ();
}
int mockDmeGet (uint32_t attribute, uint32_t selector, uint32_t *value)
{
  (void) attribute;
  (void) selector;
  if (!gHost.ready || !value || gHostPanic || !hostPowerClocksUp ()) return 0;
  if (!hostPowerCanTouchMmio ()) return 0;
  *value = read32 (gHost.hc, 0x9c);
  return 1;
}

void testUnclockedEarlyReturns ()
{
  initHealthyController ();
  gMockIrqDispatches = 0;
  uint32_t v = 0x1234U;

  // Clocked & unblocked: both proceed.
  mockHostInterrupt ();
  assert (gMockIrqDispatches == 1);
  assert (mockDmeGet (0x41, 0, &v) == 1);

  // Clocks down: both return early with zero MMIO reads/writes.
  gMock.clocksUp = false;
  mockHostInterrupt ();
  assert (gMockIrqDispatches == 1);
  assert (mockDmeGet (0x41, 0, &v) == 0);
  assert (gMock.mmioReadsWhileUnclocked == 0);
  assert (gMock.mmioWritesWhileUnclocked == 0);

  // Clocks up, but gPanicClockBlocked armed (race window between IRQ mask and clock gate): both return early.
  gMock.clocksUp = true;
  gPanicClockBlocked = true;
  mockHostInterrupt ();
  assert (gMockIrqDispatches == 1);
  assert (mockDmeGet (0x41, 0, &v) == 0);
  assert (gMock.mmioReadsWhileUnclocked == 0);
  assert (gMock.mmioWritesWhileUnclocked == 0);
}

// 8. When phyResetPending is true after clock restore (e.g. mem_phy collapsed or START_CONTROL=0),
//    resume skips DME_HIBERNATE_EXIT even if HC registers look retained, runs cold PHY rebuild
//    with coldPhy=true, and clears phyResetPending once cold rebuild succeeds.
void testPhyResetPendingSkipsLinkUpAndClearsAfterColdRebuild ()
{
  initHealthyController ();
  gMock.gdscCollapsed = false;
  gMock.hcRetained = true;
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.phyResetPending = true;

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gMock.phyResetPending);
  assert (gMock.lastColdPhy);
  assert (indexOf (Event::DmeHibern8Exit) < 0);
  const int idxRestore = indexOf (Event::RestoreClocks);
  const int idxCold = indexOf (Event::ColdRebuild);
  const int idxEn = indexOf (Event::IrqEnable);
  assert (idxRestore >= 0 && idxCold > idxRestore && idxEn > idxCold);
}

// 9. s2idle wipes UFSHCI IE (0x24 -> 0) while HCE/UTRLBA look retained:
//    hostResume() must unconditionally re-enable IE, verify 0x24 readback BEFORE unmasking GIC SPI,
//    clear irqDisabled, and run one IRQ-mode hostNop() probe.
void testResumeReenablesWipedIeAndRunsIrqNop ()
{
  initHealthyController ();
  gMock.wipeIeOnResume = true;
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.nopWasIrq.clear ();

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (gMock.irqModeActive);
  assert (gMock.regs[0x24 >> 2] == kUfsIrqEnableMask);
  assert (gPower.lastIeExpected == kUfsIrqEnableMask);
  assert (gPower.lastIeReadback == kUfsIrqEnableMask);
  assert (gPower.irqVerifyFailures == 0);
  assert (gPower.irqPolledFallbacks == 0);
  assert (!gHost.poisoned && gHost.ready);

  // Ordering: RestoreClocks -> DmeHibern8Exit -> polled Nop -> IeEnable -> IrqEnable -> IRQ-mode Nop.
  const int idxRestore = indexOf (Event::RestoreClocks);
  const int idxExit = indexOf (Event::DmeHibern8Exit);
  const int idxPolledNop = indexOf (Event::Nop, static_cast<size_t> (idxExit));
  const int idxIe = indexOf (Event::IeEnable, static_cast<size_t> (idxPolledNop));
  const int idxEn = indexOf (Event::IrqEnable, static_cast<size_t> (idxIe));
  const int idxIrqNop = indexOf (Event::Nop, static_cast<size_t> (idxEn));
  assert (idxRestore >= 0 && idxExit > idxRestore && idxPolledNop > idxExit &&
          idxIe > idxPolledNop && idxEn > idxIe && idxIrqNop > idxEn);
  assert (gMock.nopWasIrq.size () == 2);
  assert (!gMock.nopWasIrq[0]);  // hostLinkUp NOP ran polled while irqDisabled==true
  assert (gMock.nopWasIrq[1]);   // post-enable verify NOP ran in IRQ mode!
}

// 10. UFSHCI IE (0x24) readback mismatch on resume escalates to hostColdRebuild(), retries IE + IRQ-NOP,
//     and resumes cleanly in IRQ mode.
void testResumeIeReadbackMismatchEscalatesToColdRebuild ()
{
  initHealthyController ();
  gMock.wipeIeOnResume = true;
  gMock.failIeReadbackOnce = true;
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.nopWasIrq.clear ();

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (gMock.irqModeActive);
  assert (gPower.irqVerifyFailures == 1);
  assert (gPower.coldRebuilds == 1);
  assert (gPower.irqPolledFallbacks == 0);
  assert (gPower.lastIeExpected == kUfsIrqEnableMask);
  assert (gPower.lastIeReadback == kUfsIrqEnableMask);
  assert (indexOf (Event::ColdRebuild) >= 0);
  assert (indexOf (Event::ClearProbeQuarantine) >= 0);
  assert (gMock.nopWasIrq.size () == 2 && gMock.nopWasIrq[1]);
}

// 11. Broken GIC SPI delivery across s2idle (IE readback OK, controller DB==0, IRQ-mode NOP fails):
//     hostResume() falls back cleanly to polled mode without panicking or leaving transport poisoned.
void testResumeIrqNopFailureFallsBackToPolled ()
{
  initHealthyController ();
  gMock.wipeIeOnResume = true;
  gMock.failIrqNopAlways = true;
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.nopWasIrq.clear ();

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (!gMock.irqModeActive);
  assert (gMock.regs[0x24 >> 2] == 0);
  assert (gPower.irqVerifyFailures == 1);
  assert (gPower.irqPolledFallbacks == 1);
  assert (!gHost.poisoned && gHost.ready);
  assert (!gMock.panicked);
  assert (indexOf (Event::PolledFallback) >= 0);
  // 3 NOPs: polled in hostLinkUp, failed IRQ-mode verify, succeeded polled fallback verify.
  assert (gMock.nopWasIrq.size () == 3);
  assert (!gMock.nopWasIrq[0] && gMock.nopWasIrq[1] && !gMock.nopWasIrq[2]);
}

// 12. IRQ-mode NOP failure with stuck controller doorbell (DB!=0): clears probe quarantine,
//     escalates to hostColdRebuild(), retries IRQ-NOP, and recovers in IRQ mode (no panic).
void testResumeIrqNopStuckDoorbellEscalatesAndRecovers ()
{
  initHealthyController ();
  gMock.failIrqNopOnce = true;
  gMock.stuckDbOnIrqNopFail = true;
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.nopWasIrq.clear ();

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (gMock.irqModeActive);
  assert (gMock.regs[0x58 >> 2] == 0);
  assert (gMock.regs[0x24 >> 2] == kUfsIrqEnableMask);
  assert (gPower.irqVerifyFailures == 1);
  assert (gPower.coldRebuilds == 1);
  assert (gPower.irqPolledFallbacks == 0);
  assert (!gHost.poisoned && gHost.ready);
  assert (!gMock.panicked);
  assert (indexOf (Event::ColdRebuild) >= 0);
  // 3 NOPs: polled in hostLinkUp, failed IRQ-mode verify, succeeded post-rebuild IRQ-mode verify.
  assert (gMock.nopWasIrq.size () == 3);
  assert (!gMock.nopWasIrq[0] && gMock.nopWasIrq[1] && gMock.nopWasIrq[2]);
}

// 13. UFSHCI 2.1/4.0 legacy SDB controllers may mask bits 16..18 (CEFEE/SQEE/CQEE) as RO-0
//     (reading back 0x01881 or 0x11881 for 0x71881): resume MUST pass without triggering cold rebuild
//     or polled fallback, while still rejecting 0xffffffff (bus abort) or missing UTRCS/fatal bits.
void testResumeMaskedOptionalIeBitsPassesWithoutColdRebuild ()
{
  // Predicate edge cases.
  assert (ufsIrqReadbackValid (0x71881U, false));
  assert (ufsIrqReadbackValid (0x11881U, false));
  assert (ufsIrqReadbackValid (0x01881U, false));
  assert (!ufsIrqReadbackValid (0x01880U, false));     // missing UTRCS bit 0
  assert (!ufsIrqReadbackValid (0x00001U, false));     // missing DFEE/HCFEE/SBFEE
  assert (!ufsIrqReadbackValid (0x00000U, false));     // wiped IE
  assert (!ufsIrqReadbackValid (0xffffffffU, false));  // unclocked all-1s
  assert (!ufsIrqReadbackValid (0x01881U, true));      // AH8 active requires 0x60
  assert (ufsIrqReadbackValid (0x018e1U, true));       // AH8 active with RO-0 bits 16..18

  // End-to-end resume with bits 16..18 RO-0 (readback 0x01881) and 17..18 RO-0 (readback 0x11881).
  for (uint32_t hwMask : { 0x0000ffffU, 0x0001ffffU }) {
    initHealthyController ();
    gMock.wipeIeOnResume = true;
    gMock.ieHwWriteMask = hwMask;
    assert (hostSuspend ());
    gMock.events.clear ();
    gMock.nopWasIrq.clear ();

    assert (hostResume ());
    assert (gPower.state == UfsPower::On);
    assert (!gPower.irqDisabled);
    assert (gMock.irqModeActive);
    assert (gPower.lastIeExpected == kUfsIrqEnableMask);
    assert (gPower.lastIeReadback == (kUfsIrqEnableMask & hwMask));
    assert (gPower.coldRebuilds == 0);
    assert (gPower.irqVerifyFailures == 0);
    assert (gPower.irqPolledFallbacks == 0);
    assert (indexOf (Event::ColdRebuild) < 0);
    assert (indexOf (Event::PolledFallback) < 0);
    assert (gMock.nopWasIrq.size () == 2 && !gMock.nopWasIrq[0] && gMock.nopWasIrq[1]);
  }
}

// 14. Suspend masks controller IE=0 and clears stale non-fatal IS BEFORE disabling GIC SPI
//     and before setting gPanicClockBlocked, preserving fatal IS evidence.
void testSuspendMasksIeBeforeGicDisableAndClockGate ()
{
  initHealthyController ();
  gMock.regs[0x20 >> 2] = kUfsIrqUtrcs | 0x400U | 0x40U | 0x04U;  // UTRCS | UCCS | UHES | UE
  assert (hostSuspend ());
  assert (gMock.regs[0x24 >> 2] == 0U);
  assert (gMock.regs[0x20 >> 2] == 0U);
  assert (gMock.observedIeAtIrqDisable == 0U);
  assert (!gMock.observedClockBlockedAtIrqDisable);
  assert (gMock.observedIeAtGateClocks == 0U);
  assert (!gMock.gicSpiEnabled);
}

// 15. Spurious SPI delivery while clocks are gated or gPanicClockBlocked is armed (e.g. GIC
//     secondary-CPU wake re-enabling SPI 297 before NativeUfs::setPowerState(kOn)) immediately
//     disables the GIC SPI in ISR with zero UFSHCI MMIO and counts spuriousBlockedIrqs.
void testSpuriousBlockedIrqMasksGicSpiWithoutMmio ()
{
  initHealthyController ();
  gMockIrqDispatches = 0;
  assert (hostSuspend ());
  assert (!gMock.clocksUp && gPanicClockBlocked && !gMock.gicSpiEnabled);

  // Case A: GIC re-enabled SPI while clocks are still gated.
  gMock.gicSpiEnabled = true;
  mockHostInterrupt ();
  assert (!gMock.gicSpiEnabled);
  assert (gMock.gicSpiDisablesFromIsr == 1);
  assert (gPower.spuriousBlockedIrqs == 1);
  assert (gMockIrqDispatches == 0);
  assert (gMock.mmioReadsWhileUnclocked == 0 && gMock.mmioWritesWhileUnclocked == 0);

  // Case B: clocks back up, but gPanicClockBlocked still armed (mid-resume before IeEnable).
  gMock.clocksUp = true;
  gMock.gicSpiEnabled = true;
  mockHostInterrupt ();
  assert (!gMock.gicSpiEnabled);
  assert (gMock.gicSpiDisablesFromIsr == 2);
  assert (gPower.spuriousBlockedIrqs == 2);
  assert (gMockIrqDispatches == 0);
}

// 16. Stale non-fatal IS bits and UTRIACR (0x4c) left across s2idle are cleared before unmasking
//     IE and GIC SPI on resume, preventing post-wake level-IRQ storms and aggregation delays.
void testResumeClearsStaleNonFatalIsAndUtriacrBeforeUnmask ()
{
  initHealthyController ();
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.nopWasIrq.clear ();
  gMock.regs[0x20 >> 2] = kUfsIrqUtrcs | kUfsIrqHibern8 | 0x400U | 0x10U | 0x04U;
  gMock.regs[0x4c >> 2] = 0x80001010U;  // stale interrupt aggregation enabled

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (gMock.regs[0x4c >> 2] == 0U);
  assert ((gMock.regs[0x20 >> 2] & kUfsIrqNonFatalMask) == 0U);
  assert (gMock.regs[0x24 >> 2] == kUfsIrqEnableMask);
  assert (gMock.gicSpiEnabled);
  assert (gPower.irqVerifyFailures == 0);
  assert (gPower.coldRebuilds == 0);
}

// 17. Latched fatal IS bit on resume refuses to unmask IE/SPI (prevents instant fatal storm)
//     and escalates cleanly to hostColdRebuild() -> IRQ verify -> PASS.
void testResumeLatchedFatalIsEscalatesToColdRebuild ()
{
  initHealthyController ();
  assert (hostSuspend ());
  gMock.events.clear ();
  gMock.nopWasIrq.clear ();
  gMock.regs[0x20 >> 2] = 0x00001000U;  // SBFES latched

  assert (hostResume ());
  assert (gPower.state == UfsPower::On);
  assert (!gPower.irqDisabled);
  assert (gMock.irqModeActive);
  assert (gPower.irqVerifyFailures == 1);
  assert (gPower.coldRebuilds == 1);
  assert (gPower.irqPolledFallbacks == 0);
  assert (gMock.regs[0x24 >> 2] == kUfsIrqEnableMask);
  assert (gMock.gicSpiEnabled);
  assert (indexOf (Event::ColdRebuild) >= 0);
}

// 18. Racing ISR/event between first hostPowerMaskIrqController() and hostPowerSetIrqEnabled(false):
//     post-disable hostPowerMaskIrqController() guarantees IE==0 and non-fatal IS==0 before GateClocks.
void testSuspendIrqRaceAfterIeMaskStaysMaskedBeforeClockGate ()
{
  initHealthyController ();
  gMock.simulateRacingIsrDuringDisable = true;
  assert (hostSuspend ());
  assert (gMock.observedIeAtIrqDisable == 0U);
  assert (gMock.observedIeAtGateClocks == 0U);
  assert (gMock.regs[0x24 >> 2] == 0U);
  assert ((gMock.regs[0x20 >> 2] & kUfsIrqNonFatalMask) == 0U);
  assert (!gMock.gicSpiEnabled);
  assert (gPanicClockBlocked);
}

// 19. Resume balances hostPowerSetResumeOwner(true/false) around hostLinkRestore and invokes
//     hostRestoreWriteBooster() on both warm Hibern8 wake and cold rebuild while gHostHeld is
//     still held and gPanicClockBlocked is already cleared (never on failed resume).
void testResumeRestoresWriteBoosterAndBalancesResumeOwner ()
{
  // Warm Hibern8 wake:
  initHealthyController ();
  assert (hostSuspend ());
  assert (hostResume ());
  assert (!gMock.resumeOwnerActive);
  assert (gMock.resumeOwnerSetCount == 1 && gMock.resumeOwnerClearCount == 1);
  assert (gMock.wbRestoreCalls == 1);
  assert (!gMock.observedClockBlockedAtWbRestore);
  assert (gMock.observedHeldAtWbRestore);

  // Cold rebuild wake (GDSC collapsed / HC not retained):
  initHealthyController ();
  gMock.gdscCollapsed = true;
  gMock.hcRetained = false;
  assert (hostSuspend ());
  assert (hostResume ());
  assert (!gMock.resumeOwnerActive);
  assert (gMock.resumeOwnerSetCount == 1 && gMock.resumeOwnerClearCount == 1);
  assert (gMock.wbRestoreCalls == 1);
  assert (!gMock.observedClockBlockedAtWbRestore);
  assert (gMock.observedHeldAtWbRestore);

  // Failed clock restore on resume: WB restore must NOT run.
  initHealthyController ();
  gMock.failRestoreClocks = true;
  assert (hostSuspend ());
  assert (!hostResume ());
  assert (gMock.panicked);
  assert (!gMock.resumeOwnerActive);
  assert (gMock.wbRestoreCalls == 0);
}

// 20. Suspend disarms the async watchdog and synchronously quiesces it unlocked BEFORE gating clocks.
void testSuspendQuiescesTimeoutBeforeClockGate ()
{
  initHealthyController ();
  assert (hostSuspend ());
  const int disarmIdx = indexOf (Event::DisarmTimeout);
  const int quiesceIdx = indexOf (Event::WaitTimeoutQuiesced);
  const int gateIdx = indexOf (Event::GateClocks);
  assert (disarmIdx >= 0);
  assert (quiesceIdx > disarmIdx);
  assert (gateIdx > quiesceIdx);
}

}  // namespace

int main ()
{
  testSuspendResumeIrqOrdering ();
  testColdRebuildResumeEnablesIrqLast ();
  testGateFailureRollbackReenablesIrq ();
  testIrqDisableFailureSkipsClockGate ();
  testGateRollbackDownPanicsWithIrqMasked ();
  testEarlyAbortsNeverMaskIrq ();
  testUnclockedEarlyReturns ();
  testPhyResetPendingSkipsLinkUpAndClearsAfterColdRebuild ();
  testResumeReenablesWipedIeAndRunsIrqNop ();
  testResumeIeReadbackMismatchEscalatesToColdRebuild ();
  testResumeIrqNopFailureFallsBackToPolled ();
  testResumeIrqNopStuckDoorbellEscalatesAndRecovers ();
  testResumeMaskedOptionalIeBitsPassesWithoutColdRebuild ();
  testSuspendMasksIeBeforeGicDisableAndClockGate ();
  testSpuriousBlockedIrqMasksGicSpiWithoutMmio ();
  testResumeClearsStaleNonFatalIsAndUtriacrBeforeUnmask ();
  testResumeLatchedFatalIsEscalatesToColdRebuild ();
  testSuspendIrqRaceAfterIeMaskStaysMaskedBeforeClockGate ();
  testResumeRestoresWriteBoosterAndBalancesResumeOwner ();
  testSuspendQuiescesTimeoutBeforeClockGate ();
  std::puts ("power_suspend: PASS (20 tests)");
  return 0;
}
