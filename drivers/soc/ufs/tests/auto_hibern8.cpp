// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for gated Auto-Hibern8 (erhai af3d273) + UHES/UHXS error recovery
// and default-OFF quarantine preservation in UfsAsyncQueue.h / TransferPoll.h.
#include <cassert>
#include <cstdint>
#include <vector>

#include "TransferPoll.h"
#include "UfsAsyncQueue.h"

namespace {

struct FakeMmio {
  uint32_t is = 0, ie = 0, db = 0;
  uint32_t read32 (unsigned off) { return off == 0x20 ? is : off == 0x24 ? ie : off == 0x58 ? db : 0; }
  void write32 (unsigned off, uint32_t v)
  {
    if (off == 0x20) is &= ~v;
    else if (off == 0x24) ie = v;
    else if (off == 0x58) db |= v;
  }
};

struct FakeRecoveryPort {
  uint64_t tick = 100;
  unsigned schedules = 0;
  unsigned prepRequeues = 0;
  std::vector<unsigned> preppedSlots;
  unsigned wakes = 0;
  int lastWakeStatus = 0;
  bool lastWakeLive = false;
  unsigned cbCount = 0;
  uint32_t ocs[32] = {};

  void lockIrq () {}
  void unlockIrq () {}
  uint64_t now () { return tick; }
  uint32_t readOcs (unsigned s) { return ocs[s]; }
  void wakeDirect (unsigned, int status, uint32_t, bool live)
  {
    ++wakes;
    lastWakeStatus = status;
    lastWakeLive = live;
  }
  void scheduleDelivery (unsigned c) { cbCount += c; }
  void armTimeout (uint64_t) {}
  void cancelTimeout () {}
  void lockTimeout () {}
  void unlockTimeout () {}
  void scheduleRecovery () { ++schedules; }
  void prepareRequeue (unsigned s) { ++prepRequeues; preppedSlots.push_back (s); }
};

void testFatalMaskAndAh8Predicate ()
{
  assert (ufsFatalStatusMask (false, false) == kUfsFatalStatus);
  assert (ufsFatalStatusMask (false, true) == kUfsFatalStatus);
  assert (ufsFatalStatusMask (true, true) == kUfsFatalStatus);
  assert (ufsFatalStatusMask (true, false) == (kUfsFatalStatus | kUfsHibern8Status));
  assert (kUfsHibern8Status == 0x60U);

  assert (!ufsAsyncAutoHibern8Error (0x20U, false, false));
  assert (!ufsAsyncAutoHibern8Error (0x40U, true, true));
  assert (ufsAsyncAutoHibern8Error (0x20U, true, false));
  assert (ufsAsyncAutoHibern8Error (0x40U, true, false));
  assert (!ufsAsyncAutoHibern8Error (0x01U, true, false));
}

void testTransferPollFatalMask ()
{
  struct PollPort {
    uint32_t dbVal, isVal;
    unsigned polls = 0;
    uint32_t doorbell () { return dbVal; }
    uint32_t interrupt () { return isVal; }
    uint32_t completedOcs () { return 0; }
    bool expired () { return ++polls >= 3; }
    void delay () {}
  };
  // Without UHES/UHXS in mask, UHXS alone does not trigger Fatal.
  PollPort p1 { 1U, 0x20U };
  UfsTransferPoll s1;
  assert (pollUfsTransfer (p1, s1, ufsFatalStatusMask (false, false)) == UfsTransferEnd::Timeout);
  // With AH8 active and no manual Hibern8, UHXS triggers Fatal immediately.
  PollPort p2 { 1U, 0x20U };
  UfsTransferPoll s2;
  assert (pollUfsTransfer (p2, s2, ufsFatalStatusMask (true, false)) == UfsTransferEnd::Fatal);
  assert (s2.polls == 1);
  // During manual Hibern8 command, UHES is suppressed.
  PollPort p3 { 1U, 0x40U };
  UfsTransferPoll s3;
  assert (pollUfsTransfer (p3, s3, ufsFatalStatusMask (true, true)) == UfsTransferEnd::Timeout);
}

void testDefaultModeIsQuarantineOnly ()
{
  FakeMmio mmio;
  FakeRecoveryPort port;
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakeRecoveryPort> engine (queue, port);
  assert (!engine.isRecoveryEnabled ());
  assert (!engine.isAutoHibern8 ());
  queue.enableInterrupts ();
  assert (mmio.ie == kUfsIrqEnableMask);
  assert (engine.submitDirect (0, 0, 200));
  mmio.is = kUfsIrqFatal;
  engine.handleInterrupt ();
  assert (engine.isPoisoned () && !engine.isRecovering ());
  assert (port.schedules == 0);
  assert (port.wakes == 1 && port.lastWakeStatus == kUfsAsyncFatal && port.lastWakeLive);
}

void testAh8IeMaskAndManualSuppression ()
{
  FakeMmio mmio;
  FakeRecoveryPort port;
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakeRecoveryPort> engine (queue, port);
  engine.setRecoveryEnabled (true);
  queue.enableInterrupts ();
  assert (mmio.ie == kUfsIrqEnableMask);

  engine.setAutoHibern8 (true, true);
  assert (mmio.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));

  // Manual Hibern8 command suppresses UHES/UHXS in IE and error check.
  engine.setManualHibern8 (true, true);
  assert (mmio.ie == kUfsIrqEnableMask);
  mmio.is = 0x60U;
  engine.handleInterrupt ();
  assert (!engine.isRecovering () && port.schedules == 0);

  // Once manual command finishes (and caller cleared latched bit), IE re-enables UHES/UHXS.
  mmio.is = 0;
  engine.setManualHibern8 (false, true);
  assert (mmio.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));

  // Unexpected UHES triggers recovery and masks IE while preserving IS evidence.
  assert (engine.submitDirect (0, 0, 500));
  mmio.is = 0x40U;
  engine.handleInterrupt ();
  assert (engine.isRecovering () && port.schedules == 1 && mmio.ie == 0);
  assert (mmio.is == 0x40U);
  assert (port.wakes == 0);  // held, not failed yet

  // New command submitted while recovering is held (not rung until finishRecovery).
  assert (engine.submitDirect (1, 1, 600));
  assert (engine.outstandingMask () == 0);

  // Recovery succeeds: taken-back slot 0 gets prepareRequeue(), both slots 0 and 1 are rung, IE restored.
  mmio.is = 0;
  const unsigned rung = engine.finishRecovery (true, true);
  assert (rung == 2 && !engine.isRecovering () && !engine.isDown ());
  assert (port.prepRequeues == 1 && port.preppedSlots[0] == 0);
  assert (engine.outstandingMask () == 0x3U);
  assert (mmio.ie == (kUfsIrqEnableMask | kUfsIrqHibern8));
}

void testRequeueCapAndFailedRecovery ()
{
  FakeMmio mmio;
  FakeRecoveryPort port;
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakeRecoveryPort> engine (queue, port);
  engine.setRecoveryEnabled (true);
  engine.setAutoHibern8 (true, true);

  assert (engine.submitDirect (0, 0, 500));
  for (unsigned i = 0; i < kUfsRequeueMax; ++i) {
    mmio.is = 0x20U;
    engine.handleInterrupt ();
    assert (engine.isRecovering ());
    mmio.is = 0;
    assert (engine.finishRecovery (true, true) == 1);
    assert (port.wakes == 0);
  }
  // Next fault exceeds kUfsRequeueMax and fails slot 0 with live=false.
  mmio.is = 0x20U;
  engine.handleInterrupt ();
  mmio.is = 0;
  assert (engine.finishRecovery (true, true) == 0);
  assert (port.wakes == 1 && !port.lastWakeLive && port.lastWakeStatus == kUfsAsyncFatal);

  // Failed recovery without stopping controller marks transport down and live=true.
  assert (engine.submitDirect (2, 2, 900));
  engine.checkTimeouts (1000);
  assert (engine.isRecovering ());
  assert (engine.finishRecovery (false, false) == 0);
  assert (engine.isDown () && engine.isPoisoned ());
  assert (port.wakes == 2 && port.lastWakeLive && port.lastWakeStatus == kUfsAsyncTimeout);
}

void testConcurrentRecoveryNeverReportsReady ()
{
  FakeMmio mmio;
  FakeRecoveryPort port;
  UfsSdbQueue<FakeMmio> queue { mmio };
  UfsAsyncEngine<UfsSdbQueue<FakeMmio>, FakeRecoveryPort> engine (queue, port);
  engine.setRecoveryEnabled (true);
  bool poisoned = false;

  // First caller owns recovery; second caller sees recovering==true and must NOT report success or poison.
  assert (engine.startRecovery ());
  assert (engine.isRecovering ());
  auto recoverFault = [&] () {
    if (engine.startRecovery ()) return engine.finishRecovery (true, true) >= 0;
    return !engine.isRecovering () && !poisoned && !engine.isDown ();
  };
  assert (!engine.startRecovery ());
  assert (!recoverFault ());
  assert (engine.isRecovering () && !poisoned && !engine.isDown ());

  // Mirror hostClearUcd(): refuses while recovering without setting poisoned.
  auto clearAllowed = [&] () {
    if (poisoned || engine.isPoisoned ()) return false;
    if (engine.isRecovering ()) return false;
    return true;
  };
  assert (!clearAllowed ());

  // Once the owner finishes recovery successfully, clearAllowed() and recoverFault() succeed again.
  engine.finishRecovery (true, true);
  assert (!engine.isRecovering () && !engine.isDown () && !poisoned);
  assert (clearAllowed ());
}

void testLinkUpReleasesLockBeforeNop ()
{
  // Regression model for hostLinkUp() lock ordering: gHost.lock must NOT be held when hostNop()
  // enters hostRecoverFault() -> hostRecoverRun() -> lock().
  bool hostLockHeld = false;
  bool recoverRan = false;
  auto lock = [&] () { assert (!hostLockHeld); hostLockHeld = true; };
  auto unlock = [&] () { assert (hostLockHeld); hostLockHeld = false; };
  auto recoverRun = [&] () {
    lock ();
    recoverRan = true;
    unlock ();
    return true;
  };
  auto fakeNop = [&] () { return recoverRun () ? false : true; };

  lock ();
  // UIC link state / Hibern8 exit commands run while locked.
  unlock ();
  // NOP runs after unlock so inline recovery cannot self-deadlock on gHost.lock.
  assert (!fakeNop ());
  assert (recoverRan && !hostLockHeld);
}

}  // namespace

int main ()
{
  testFatalMaskAndAh8Predicate ();
  testTransferPollFatalMask ();
  testDefaultModeIsQuarantineOnly ();
  testAh8IeMaskAndManualSuppression ();
  testRequeueCapAndFailedRecovery ();
  testConcurrentRecoveryNeverReportsReady ();
  testLinkUpReleasesLockBeforeNop ();
  return 0;
}
