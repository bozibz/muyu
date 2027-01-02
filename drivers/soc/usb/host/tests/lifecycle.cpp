// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "ControllerLoan.h"
#include "PortRole.h"
#include "UsbHandoff.h"
#include <cassert>
#include <initializer_list>

using namespace pianousbhost;

namespace {

struct RoleSwapSession {
  RoleSwitch rs;
  ControllerLoan loan;
  LoanEnd ended = LoanEnd::none;
  bool startOk = true;
  bool returnOk = true;

  RoleSwapSession()
  {
    rs.enabled = true;
    rs.debounceMs = 1000;
  }

  bool hosting() const { return loan.phase == LoanPhase::host && rs.current == Role::host; }

  SwitchAction pass(Role decided, bool connected, uint64_t now)
  {
    SwitchAction a = rs.step(decided, connected, now);
    ended = LoanEnd::none;
    if (loan.phase == LoanPhase::starting || loan.phase == LoanPhase::host) {
      ended = loan.end(now, true, connected, decided == Role::host, false);
      if (ended != LoanEnd::none) a = SwitchAction::toDevice;
    }
    if (a == SwitchAction::toHost) {
      if (loan.begin(now, 0, false)) {
        if (startOk) {
          loan.started();
          rs.done(a, true);
        } else {
          loan.returning();
          loan.returned(true, true, true);
          rs.done(a, false);
        }
      } else {
        rs.done(a, false);
      }
    } else if (a == SwitchAction::toDevice && loan.returning()) {
      loan.returned(returnOk, returnOk, returnOk);
      rs.done(a, returnOk);
      rs.failedThisConnection = loanEndBars(ended) || !returnOk;
    }
    if (!connected) loan.disconnected();
    return a;
  }
};

void testSameConnectionRoleSwap()
{
  RoleSwapSession s;
  uint64_t now = 1000;

  // Initial plug as UFP enters host mode after debounce.
  assert(s.pass(Role::host, true, now) == SwitchAction::none);
  assert(s.rs.deadline() == now + s.rs.debounceMs);
  now += s.rs.debounceMs;
  assert(s.pass(Role::host, true, now) == SwitchAction::toHost);
  assert(s.hosting() && s.rs.toHost == 1);

  // Same-connection swap UFP -> DFP: clean return unlatches and does not bar the connection.
  assert(s.pass(Role::device, true, ++now) == SwitchAction::toDevice);
  assert(s.ended == LoanEnd::role && !s.rs.failedThisConnection);
  assert(s.loan.phase == LoanPhase::device && !s.loan.latched);

  // Same-connection swap DFP -> UFP (no unplug): waits debounce, then resumes host mode.
  assert(s.pass(Role::host, true, ++now) == SwitchAction::none);
  assert(s.rs.deadline() == now + s.rs.debounceMs);
  now += s.rs.debounceMs;
  assert(s.pass(Role::host, true, now) == SwitchAction::toHost);
  assert(s.hosting() && s.rs.toHost == 2);

  // Timeout still bars another session until unplug (and leaves deadline() == 0).
  s.loan.deadline = now + 500;
  now += 500;
  assert(s.pass(Role::host, true, now) == SwitchAction::toDevice);
  assert(s.ended == LoanEnd::timeout && s.rs.failedThisConnection && s.loan.latched);
  assert(s.rs.deadline() == 0);
  now += s.rs.debounceMs;
  assert(s.pass(Role::host, true, now) == SwitchAction::none && !s.hosting() && s.rs.deadline() == 0);
  s.pass(Role::device, false, ++now);
  assert(!s.loan.latched && !s.rs.failedThisConnection);
  assert(s.pass(Role::host, true, ++now) == SwitchAction::none);
  now += s.rs.debounceMs;
  assert(s.pass(Role::host, true, now) == SwitchAction::toHost && s.hosting() && s.rs.toHost == 3);

  // Startup failure bars the connection until unplug without leaving a past deadline.
  s.pass(Role::device, false, ++now);
  s.startOk = false;
  assert(s.pass(Role::host, true, ++now) == SwitchAction::none);
  now += s.rs.debounceMs;
  assert(s.pass(Role::host, true, now) == SwitchAction::toHost && !s.hosting());
  assert(s.rs.failedThisConnection && s.rs.deadline() == 0);
  s.pass(Role::device, false, ++now);
  s.startOk = true;
  assert(s.pass(Role::host, true, ++now) == SwitchAction::none);
  now += s.rs.debounceMs;
  assert(s.pass(Role::host, true, now) == SwitchAction::toHost && s.hosting() && s.rs.toHost == 4);

  // When begin() refuses, rs.done(toHost, false) prevents a past-deadline 1 ms spin.
  {
    RoleSwapSession r;
    uint64_t t = 500;
    r.loan.latched = true;
    assert(r.pass(Role::host, true, t) == SwitchAction::none && r.rs.deadline() == t + r.rs.debounceMs);
    t += r.rs.debounceMs;
    assert(r.pass(Role::host, true, t) == SwitchAction::toHost && !r.hosting());
    assert(r.rs.failedThisConnection && r.rs.deadline() == 0);
    assert(r.pass(Role::host, true, t + 1) == SwitchAction::none && r.rs.deadline() == 0);
  }

  // Failed reclaim after a role swap holds the controller and bars even subsequent plugs.
  {
    RoleSwapSession f;
    uint64_t t = 500;
    assert(f.pass(Role::host, true, t) == SwitchAction::none);
    t += f.rs.debounceMs;
    assert(f.pass(Role::host, true, t) == SwitchAction::toHost && f.hosting());
    f.returnOk = false;
    assert(f.pass(Role::device, true, ++t) == SwitchAction::toDevice && f.ended == LoanEnd::role);
    assert(f.loan.phase == LoanPhase::held && f.loan.latched && f.rs.failedThisConnection && f.rs.deadline() == 0);
    t += f.rs.debounceMs;
    assert(f.pass(Role::host, true, t) == SwitchAction::none && !f.hosting() && f.rs.deadline() == 0);
    f.pass(Role::device, false, ++t);
    assert(f.pass(Role::host, true, ++t) == SwitchAction::none);
    t += f.rs.debounceMs;
    assert(f.pass(Role::host, true, t) == SwitchAction::toHost && !f.hosting());
    assert(f.loan.phase == LoanPhase::held && f.rs.failedThisConnection && f.rs.deadline() == 0);
  }
}

}  // namespace

int main()
{
  ControllerLoan c;
  assert(c.begin(100, 0, false));
  c.started();
  assert(!c.deadline);
  assert(c.end(864000000, true, true, true, true) == LoanEnd::none);
  assert(c.end(864000001, true, false, true, false) == LoanEnd::unplug);
  assert(c.returning());
  c.returned(true, true, true);
  assert(!c.begin(0, 0, false));
  c.disconnected();

  assert(c.begin(0, 3600000, false));
  c.started();
  assert(c.end(3600001, true, true, true, true) == LoanEnd::none);
  assert(c.end(3600001, true, true, false, true) == LoanEnd::role);
  assert(c.returning());
  c.returned(true, true, true);
  assert(c.phase == LoanPhase::device && !c.latched);
  // A role swap that returned cleanly allows another loan on the same connection without disconnected().
  assert(c.begin(3600002, 0, false));
  c.started();
  assert(c.end(3600003, true, true, false, true) == LoanEnd::role);
  assert(c.end(3600003, false, true, true, true) == LoanEnd::relay);
  assert(c.returning());
  c.returned(true, true, true);
  // A later barring reason (relay) overrides an earlier LoanEnd::role.
  assert(c.latched && !c.begin(3600004, 0, false));
  c.disconnected();

  assert(c.begin(3600005, 0, false));
  c.started();
  assert(c.end(3600006, true, true, false, true) == LoanEnd::role);
  assert(c.returning());
  c.returned(false, true, true);  // failed return stays held even after a role swap
  assert(c.phase == LoanPhase::held && !c.begin(3600007, 0, false));
  c.disconnected();
  assert(!c.begin(3600008, 0, false));

  assert(!loanEndBars(LoanEnd::unplug));
  assert(!loanEndBars(LoanEnd::role));
  for (auto barred : {LoanEnd::none, LoanEnd::timeout, LoanEnd::relay, LoanEnd::failure, LoanEnd::overcurrent,
                      LoanEnd::smmuFault, LoanEnd::suspend, LoanEnd::release, LoanEnd::retrain}) {
    assert(loanEndBars(barred));
  }

  ControllerLoan test;
  assert(!test.begin(0, 0, true));
  assert(test.begin(100, 1000, true));
  test.started();
  assert(test.end(1099, false, false, false, false) == LoanEnd::none);
  assert(test.end(1100, false, false, false, false) == LoanEnd::timeout);
  assert(test.returning());
  test.returned(false, true, true);
  test.disconnected();
  assert(!test.begin(0, 1000, true));

  testSameConnectionRoleSwap();

  // Busy PianoDwc3 (kHoStarting/kHoReclaiming/kHoDevice) and slow prior AppleUSBXHCI teardown (up to 15 s)
  // defer cleanly in 2 s increments without setting failedThisConnection or locking out host mode until replug.
  {
    RoleSwitch rs;
    rs.enabled = true;
    rs.debounceMs = 1000;
    ControllerLoan loan;
    bool appleGone = false;
    uint32_t dwc3State = pianousb::kHoStarting;
    bool reclaimPending = false;
    uint64_t now = 1000;

    auto stepOnce = [&](bool connected, bool sleeping) -> SwitchAction {
      SwitchAction a = rs.step(connected ? Role::host : Role::device, connected, now);
      if (!connected) {
        if (reclaimPending && loan.phase == LoanPhase::held) {
          reclaimPending = false;
          loan.phase = LoanPhase::device;
        }
        loan.disconnected();
      }
      if (a == SwitchAction::toHost && !sleeping) {
        if (!appleGone) {
          rs.defer(now + 2000);
          return SwitchAction::none;
        }
        assert(loan.begin(now, 0, false));
        const bool busy = (dwc3State == pianousb::kHoStarting || dwc3State == pianousb::kHoReclaiming ||
                           dwc3State == pianousb::kHoDevice);
        if (busy) {
          loan.returning();
          loan.returned(true, true, true);
          loan.disconnected();
          rs.defer(now + 2000);
          return SwitchAction::none;
        }
        assert(pianousb::handoffCoreFree(true, dwc3State));
        loan.started();
        rs.done(a, true);
        return SwitchAction::toHost;
      }
      return a;
    };

    // Debounce completes at t=2000; AppleUSBXHCI teardown still draining for 10 s (5 retries of 2 s).
    assert(stepOnce(true, false) == SwitchAction::none);
    now = 2000;
    for (int i = 0; i < 5; ++i) {
      assert(stepOnce(true, false) == SwitchAction::none);
      assert(!rs.failedThisConnection && rs.deferred && rs.deadline() == now + 2000);
      now += 2000;
    }
    // Apple teardown finishes at t=12000, but PianoDwc3 is mid-cold-start (kHoStarting), then kHoReclaiming, then kHoDevice.
    appleGone = true;
    for (uint32_t busySt : {uint32_t(pianousb::kHoStarting), uint32_t(pianousb::kHoReclaiming), uint32_t(pianousb::kHoDevice)}) {
      dwc3State = busySt;
      assert(stepOnce(true, false) == SwitchAction::none);
      assert(!rs.failedThisConnection && !loan.latched && rs.deferred && rs.deadline() == now + 2000);
      now += 2000;
    }
    // Once PianoDwc3 releases (kHoReleased), host mode enters cleanly without cable replug!
    dwc3State = pianousb::kHoReleased;
    assert(stepOnce(true, false) == SwitchAction::toHost);
    assert(loan.phase == LoanPhase::host && rs.current == Role::host && rs.toHost == 1);

    // Failed reclaim on end sets reclaimPending, which recovers cleanly on unplug.
    assert(loan.returning());
    loan.returned(true, true, false);
    reclaimPending = true;
    rs.done(SwitchAction::toDevice, false);
    assert(loan.phase == LoanPhase::held);
    now += 100;
    assert(stepOnce(false, false) == SwitchAction::none);
    assert(!reclaimPending && loan.phase == LoanPhase::device && !loan.latched && !rs.failedThisConnection);
  }

  // Item 3: appleGone() bounded retry and safe detach when appleTerminate() returns false
  // or kernel_thread_start() fails, preventing permanent 2 s host-mode defer wedge.
  {
    struct FakeAppleSession {
      AppleTeardown td;
      bool hasNub = true;
      bool nubDetached = false;
      bool nextSpawnOk = true;
      bool nextTerminateOk = false;
      bool asyncFinish = false;
      uint32_t spawns = 0;
      uint32_t cleanReleases = 0;
      uint32_t forceDetaches = 0;

      bool appleGone(bool allowRetry = true)
      {
        const AppleGoneAction act = td.evaluate(hasNub, nubDetached, allowRetry);
        switch (act) {
          case AppleGoneAction::alreadyGone:
            return true;
          case AppleGoneAction::wait:
            return false;
          case AppleGoneAction::releaseClean:
            hasNub = false;
            td.reset();
            ++cleanReleases;
            return true;
          case AppleGoneAction::retrySpawn:
            td.beginSpawn(true);
            ++spawns;
            if (!nextSpawnOk) {
              td.onSpawnFailed();
            } else if (!asyncFinish) {
              td.onThreadDone(nextTerminateOk);
            }
            return false;
          case AppleGoneAction::forceDetach:
            hasNub = false;
            nubDetached = true;
            td.reset();
            ++forceDetaches;
            return true;
        }
        return false;
      }
    };

    // 1. appleTerminate() returns false on an already-inactive/detached nub -> immediate clean release.
    {
      FakeAppleSession s;
      s.td.beginSpawn(false);
      s.td.onThreadDone(false);
      s.nubDetached = true;
      assert(s.appleGone(false));
      assert(!s.hasNub && s.cleanReleases == 1 && s.forceDetaches == 0 && s.spawns == 0);
      assert(s.td.load() == AppleTermState::idle && s.td.retries == 0);
    }

    // 2. appleTerminate() returns false initially, then succeeds on retry #2 -> clean recovery.
    {
      FakeAppleSession s;
      s.td.beginSpawn(false);
      s.td.onThreadDone(false);
      assert(!s.appleGone(false));  // appleDown's immediate check does not spin retries synchronously
      assert(s.hasNub && s.spawns == 0);
      // Retry #1 returns false
      s.nextTerminateOk = false;
      assert(!s.appleGone(true));
      assert(s.hasNub && s.spawns == 1 && s.td.retries == 1 && s.td.load() == AppleTermState::doneFail);
      // Retry #2 returns true
      s.nextTerminateOk = true;
      assert(!s.appleGone(true));
      assert(s.spawns == 2 && s.td.retries == 2 && s.td.load() == AppleTermState::doneOk);
      // Next portManager pass sees doneOk and releases cleanly
      assert(s.appleGone(true));
      assert(!s.hasNub && s.cleanReleases == 1 && s.forceDetaches == 0);
      assert(s.td.load() == AppleTermState::idle && s.td.retries == 0);
    }

    // 3. appleTerminate() persistently returns false -> bounded kMaxRetries retries, then forceDetach
    //    so portManager() enters host mode instead of deferring every 2 s forever.
    {
      FakeAppleSession s;
      RoleSwitch rs;
      rs.enabled = true;
      rs.debounceMs = 1000;
      uint64_t now = 1000;
      s.td.beginSpawn(false);
      s.td.onThreadDone(false);
      assert(rs.step(Role::host, true, now) == SwitchAction::none);
      now += 1000;
      for (uint32_t i = 0; i < AppleTeardown::kMaxRetries; ++i) {
        assert(rs.step(Role::host, true, now) == SwitchAction::toHost);
        assert(!s.appleGone(true));
        rs.defer(now + 2000);
        now += 2000;
      }
      assert(s.spawns == AppleTeardown::kMaxRetries && s.hasNub && s.forceDetaches == 0);
      assert(rs.step(Role::host, true, now) == SwitchAction::toHost);
      assert(s.appleGone(true));  // retries exhausted -> safe forceDetach & release
      assert(!s.hasNub && s.forceDetaches == 1 && s.cleanReleases == 0);
      rs.done(SwitchAction::toHost, true);
      assert(rs.current == Role::host && rs.toHost == 1);
    }

    // 4. kernel_thread_start() fails in appleDown() (spawnFailed): transient recovery on retry #1.
    {
      FakeAppleSession s;
      s.td.beginSpawn(false);
      s.td.onSpawnFailed();
      assert(!s.appleGone(false));
      assert(s.td.load() == AppleTermState::spawnFailed && s.hasNub);
      s.nextSpawnOk = true;
      s.nextTerminateOk = true;
      assert(!s.appleGone(true));
      assert(s.spawns == 1 && s.td.load() == AppleTermState::doneOk);
      assert(s.appleGone(true));
      assert(!s.hasNub && s.cleanReleases == 1 && s.forceDetaches == 0);
    }

    // 5. kernel_thread_start() persistently fails -> bounded retries, then safe forceDetach (no wedge).
    {
      FakeAppleSession s;
      s.td.beginSpawn(false);
      s.td.onSpawnFailed();
      s.nextSpawnOk = false;
      for (uint32_t i = 0; i < AppleTeardown::kMaxRetries; ++i) {
        assert(!s.appleGone(true));
        assert(s.td.load() == AppleTermState::spawnFailed && s.hasNub);
      }
      assert(s.spawns == AppleTeardown::kMaxRetries);
      assert(s.appleGone(true));
      assert(!s.hasNub && s.forceDetaches == 1 && s.cleanReleases == 0);
      assert(s.td.load() == AppleTermState::idle && s.td.retries == 0);
    }

    // 6. Slow in-flight thread (running) NEVER triggers retrySpawn or forceDetach while running.
    {
      FakeAppleSession s;
      s.td.beginSpawn(false);
      for (int i = 0; i < 10; ++i) {
        assert(!s.appleGone(true));
        assert(s.hasNub && s.spawns == 0 && s.forceDetaches == 0);
      }
      s.td.onThreadDone(true);
      assert(s.appleGone(true));
      assert(!s.hasNub && s.cleanReleases == 1 && s.forceDetaches == 0);
    }
  }

  // Item 3: appleDown(allowSlowTeardown = true) NEVER ignores xhciStop() failure,
  // and unplug reclaim is strictly guarded by gReturnSafe.
  {
    // Verify appleDownSafe truth table: xhciStopped == false ALWAYS returns false!
    assert(!appleDownSafe(true, true, false, false));
    assert(!appleDownSafe(true, true, true, false));
    assert(!appleDownSafe(true, false, true, false));
    assert(!appleDownSafe(false, true, true, true));
    assert(!appleDownSafe(true, false, false, true));
    assert(appleDownSafe(true, false, true, true));
    assert(appleDownSafe(true, true, false, true));
    assert(appleDownSafe(true, true, true, true));

    // Simulate liveDown() + portManager() unplug when xhciStop() fails under allowSlowTeardown=true:
    // hostEnd() must NOT be called, gReturnSafe must be false, dwc3Ask(kAskReclaim) must NOT be called
    // either on return or on subsequent unplug polls while !gReturnSafe.
    ControllerLoan loan;
    RoleSwitch rs;
    rs.enabled = true;
    rs.debounceMs = 0;
    assert(loan.begin(100, 0, false));
    loan.started();
    rs.current = Role::host;

    bool hostEndCalled = false;
    uint32_t reclaimCalls = 0;
    bool returnSafe = true;
    bool reclaimPending = false;
    bool liveActive = true;

    // End host session with xhciStop() failing under allowSlowTeardown=true.
    assert(loan.returning());
    liveActive = false;
    const bool appleDownOk = appleDownSafe(true, false, true, false);
    assert(!appleDownOk);
    returnSafe = appleDownOk && (hostEndCalled = true, true);
    assert(!hostEndCalled);
    assert(!returnSafe);

    const bool safeToReturn = returnSafe;
    const bool reclaimed = safeToReturn && (++reclaimCalls, true);
    reclaimPending = !reclaimed;
    loan.returned(safeToReturn, safeToReturn, reclaimed);
    rs.done(SwitchAction::toDevice, reclaimed);
    assert(reclaimCalls == 0);
    assert(reclaimPending && !returnSafe);
    assert(loan.phase == LoanPhase::held && loan.latched);

    // Unplug polls while !gReturnSafe must NEVER call dwc3Ask(kAskReclaim) or clear LoanPhase::held.
    for (int i = 0; i < 5; ++i) {
      assert(!canRetryUnplugReclaim(reclaimPending, liveActive, returnSafe));
      if (canRetryUnplugReclaim(reclaimPending, liveActive, returnSafe)) {
        ++reclaimCalls;
        reclaimPending = false;
        loan.phase = LoanPhase::device;
      }
      loan.disconnected();
      assert(reclaimCalls == 0);
      assert(reclaimPending && loan.phase == LoanPhase::held && loan.latched);
    }

    // Once controller stop/return later becomes safe (returnSafe = true), unplug retry proceeds cleanly.
    returnSafe = true;
    assert(canRetryUnplugReclaim(reclaimPending, liveActive, returnSafe));
    if (canRetryUnplugReclaim(reclaimPending, liveActive, returnSafe)) {
      ++reclaimCalls;
      reclaimPending = false;
      loan.phase = LoanPhase::device;
    }
    loan.disconnected();
    assert(reclaimCalls == 1);
    assert(!reclaimPending && loan.phase == LoanPhase::device && !loan.latched);
    assert(loan.begin(500, 0, false));
  }
  return 0;
}
