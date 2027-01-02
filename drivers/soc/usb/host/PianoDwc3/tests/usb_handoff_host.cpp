// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test of the controller hand-off's decisions (UsbHandoff.h): what PianoDwc3's USB thread does
// with an ask in each state, when the asking side has its answer, and when the core is free for host mode; then a model of one
// round (PianoUsbHost asks for the release, the thread parks; host mode; the core back in device mode, the reclaim, the takeover).
#include "UsbHandoff.h"
#include "DeviceLease.h"
#include <cstdio>

using namespace pianousb;
static int failures;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

// The USB thread between passes (PianoDwc3.cpp): the ask taken, the action, the state after it.
struct Thread {
  uint32_t state = kHoStarting, ask = kAskState;
  bool clocksOn = true, takeoverOk = true;
  unsigned releases = 0, takeovers = 0;
  void pass()
  {
    const uint32_t a = ask;
    ask = kAskState;
    switch (handoffDecide(state, a)) {
      case HandoffDo::release:
        releases++;
        state = kHoReleased;
        break;
      case HandoffDo::reclaim:
        // the clocks re-read first: never a VBUS-override store with them off
        if (!clocksOn) {
          state = kHoFailed;
          break;
        }
        takeovers++;
        state = takeoverOk ? kHoDevice : kHoFailed;
        break;
      default:
        break;
    }
  }
};

int main()
{
  // The table.
  CHECK(handoffDecide(kHoDevice, kAskRelease) == HandoffDo::release);
  CHECK(handoffDecide(kHoStarting, kAskRelease) == HandoffDo::nothing);   // the takeover is not through: ask again later
  CHECK(handoffDecide(kHoReleased, kAskRelease) == HandoffDo::nothing);
  CHECK(handoffDecide(kHoOff, kAskRelease) == HandoffDo::nothing);
  CHECK(handoffDecide(kHoReleased, kAskReclaim) == HandoffDo::reclaim);
  CHECK(handoffDecide(kHoFailed, kAskReclaim) == HandoffDo::reclaim);
  CHECK(handoffDecide(kHoDevice, kAskReclaim) == HandoffDo::nothing);
  CHECK(handoffDecide(kHoDevice, kAskState) == HandoffDo::nothing);
  CHECK(handoffSettled(kAskRelease, kHoReleased) && handoffSettled(kAskRelease, kHoFailed) && !handoffSettled(kAskRelease, kHoDevice));
  CHECK(handoffSettled(kAskReclaim, kHoDevice) && !handoffSettled(kAskReclaim, kHoReleased));
  CHECK(handoffCoreFree(false, kHoOff));                                     // no PianoDwc3: the core is ours
  CHECK(!handoffCoreFree(true, kHoOff) && !handoffCoreFree(true, kHoDevice) && !handoffCoreFree(true, kHoStarting));
  CHECK(handoffCoreFree(true, kHoReleased) && !handoffCoreFree(true, kHoFailed) && !handoffCoreFree(true, kHoUnsafe));
  // A round.
  Thread t;
  t.ask = kAskRelease;
  t.pass();
  CHECK(t.state == kHoStarting && t.releases == 0);   // asked too early: nothing happens, the asker defers
  t.state = kHoDevice;
  t.ask = kAskRelease;
  t.pass();
  CHECK(t.state == kHoReleased && handoffCoreFree(true, t.state));
  t.pass();
  CHECK(t.state == kHoReleased && t.releases == 1);   // parked: passes change nothing
  t.ask = kAskReclaim;
  t.pass();
  CHECK(t.state == kHoDevice && t.takeovers == 1);
  // A reclaim with the clocks off: no takeover (its override store would be the K:7dffd78b342d hazard); idle until asked again.
  t.ask = kAskRelease;
  t.pass();
  t.clocksOn = false;
  t.ask = kAskReclaim;
  t.pass();
  CHECK(t.state == kHoFailed && t.takeovers == 1);
  t.clocksOn = true;
  t.ask = kAskReclaim;
  t.pass();
  CHECK(t.state == kHoDevice && t.takeovers == 2);

  // Bounded wake recovery from kHoUnsafe / sleep-transition kHoFailed.
  {
    DeviceLease l;
    l.state = kHoDevice;
    // Healthy sleep/wake cycles do not consume wake recovery budget.
    for (unsigned i = 0; i < 8; ++i) {
      CHECK(l.onSleepPark(true) && l.state == kHoStarting && !l.sleepFailed);
      l.awake = false;
      CHECK(l.onWake() == WakeRecovery::none && l.state == kHoStarting);
      l.awake = true;
      l.noteTakeoverOk();
      CHECK(l.state == kHoDevice && l.wakeRecoveries == 0);
    }
    // Sleep 9 hits kHoUnsafe -> wake recovers back to kHoStarting -> takeover succeeds -> budget resets.
    CHECK(!l.onSleepPark(false) && l.state == kHoUnsafe && l.sleepFailed);
    l.awake = false;
    CHECK(l.onWake() == WakeRecovery::recovered && l.state == kHoStarting && l.wakeRecoveries == 1);
    l.awake = true;
    l.noteTakeoverOk();
    CHECK(l.state == kHoDevice && !l.sleepFailed && l.wakeRecoveries == 0);
    // Genuinely dead controller: bounded at kMaxWakeRecoveries (3), then stays kHoFailed safely.
    CHECK(!l.onSleepPark(false) && l.state == kHoUnsafe);
    for (unsigned i = 1; i <= DeviceLease::kMaxWakeRecoveries; ++i) {
      l.awake = false;
      CHECK(l.onWake() == WakeRecovery::recovered && l.state == kHoStarting && l.wakeRecoveries == i);
      l.awake = true;
      l.noteTakeoverFailed(true);
      CHECK(l.state == kHoFailed && l.sleepFailed);
    }
    l.awake = false;
    CHECK(l.onWake() == WakeRecovery::exhausted && l.state == kHoFailed &&
          l.wakeRecoveries == DeviceLease::kMaxWakeRecoveries);
    // Boot-time kHoFailed (sleepFailed == false) is not auto-recovered on wake.
    DeviceLease bootFail;
    bootFail.noteTakeoverFailed(false);
    CHECK(bootFail.state == kHoFailed && !bootFail.sleepFailed);
    CHECK(bootFail.onWake() == WakeRecovery::none && bootFail.state == kHoFailed);
    // Borrower loan is never stolen by wake recovery.
    DeviceLease loaned;
    int token = 1;
    loaned.state = kHoReleased;
    loaned.borrower = &token;
    CHECK(loaned.onWake() == WakeRecovery::none && loaned.state == kHoReleased && loaned.borrower == &token);
  }
  // Bounded clock/role glitch debounce and reinit retry (never permanently latch kHoUnsafe on one glitch).
  {
    DeviceLease l;
    l.state = kHoDevice;
    // Transient single/double glitches debounce without leaving kHoDevice; a healthy poll resets the streak.
    CHECK(l.notePollGlitch() == GlitchAction::debounce && l.state == kHoDevice && l.glitchStreak == 1);
    CHECK(l.notePollGlitch() == GlitchAction::debounce && l.state == kHoDevice && l.glitchStreak == 2);
    l.notePollOk();
    CHECK(l.glitchStreak == 0 && l.glitchReinits == 0 && l.state == kHoDevice);

    // Sustained glitch past kMaxGlitchDebounce triggers bounded reinit attempts back to kHoStarting.
    for (unsigned r = 1; r <= DeviceLease::kMaxGlitchReinits; ++r) {
      CHECK(l.notePollGlitch() == GlitchAction::debounce && l.state == kHoDevice);
      CHECK(l.notePollGlitch() == GlitchAction::debounce && l.state == kHoDevice);
      CHECK(l.notePollGlitch() == GlitchAction::reinit && l.state == kHoStarting &&
            l.glitchStreak == 0 && l.glitchReinits == r);
      l.noteTakeoverOk();
      CHECK(l.state == kHoDevice && l.glitchStreak == 0);
    }
    // Exhausting kMaxGlitchReinits latches kHoUnsafe.
    CHECK(l.notePollGlitch() == GlitchAction::debounce && l.state == kHoDevice);
    CHECK(l.notePollGlitch() == GlitchAction::debounce && l.state == kHoDevice);
    CHECK(l.notePollGlitch() == GlitchAction::unsafe && l.state == kHoUnsafe);
    // Wake resets glitch budgets cleanly.
    CHECK(l.onWake() == WakeRecovery::recovered && l.state == kHoStarting &&
          l.glitchStreak == 0 && l.glitchReinits == 0);
    // noteWedged() skips debounce and transitions straight to kHoStarting until budget exhausts.
    l.noteTakeoverOk();
    for (unsigned r = 1; r <= DeviceLease::kMaxGlitchReinits; ++r) {
      CHECK(l.noteWedged() == GlitchAction::reinit && l.state == kHoStarting &&
            l.glitchStreak == 0 && l.glitchReinits == r);
      l.noteTakeoverOk();
    }
    CHECK(l.noteWedged() == GlitchAction::unsafe && l.state == kHoUnsafe);
  }
  // cancelSystemSleep flag reset policy.
  {
    CHECK(sleepCancelResetsFlag(true, false));   // kIOReturnSuccess: cancelled
    CHECK(sleepCancelResetsFlag(false, true));   // kIOReturnNotReady: no sleep in progress
    CHECK(!sleepCancelResetsFlag(false, false)); // kIOReturnUnsupported / kIOReturnBusy: sleep proceeds
  }
  if (failures) {
    std::printf("usb_handoff_host: %d failure(s)\n", failures);
    return 1;
  }
  std::printf("usb_handoff_host: all hand-off decision tests passed\n");
  return 0;
}
