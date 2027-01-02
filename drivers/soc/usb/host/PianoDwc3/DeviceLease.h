// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "UsbHandoff.h"
#include "UsbDomain.h"
#include "Dwc3Regs.h"

namespace pianousb {
enum class WakeRecovery : uint8_t {
  none,      // no recovery needed or not eligible (e.g. off, released, borrower present)
  recovered, // moved back to kHoStarting; caller resets takeoverAttempts and runs takeover()
  exhausted, // eligible fault state, but bounded wake recovery cap reached
};

enum class GlitchAction : uint8_t {
  debounce,  // transient clock/role glitch: disarm IRQ and retry briefly without latching kHoUnsafe
  reinit,    // sustained past debounce threshold: transition to kHoStarting for bounded takeover()
  unsafe,    // reinit budget exhausted: latch kHoUnsafe and drop link
};

// All transitions and polling are serialized by the device service lock.
// The loan includes the entire controller, QSCRATCH, PHY and the pinned S1.
struct DeviceLease {
  static constexpr unsigned kMaxWakeRecoveries = 3;
  static constexpr unsigned kMaxGlitchDebounce = 3;
  static constexpr unsigned kMaxGlitchReinits = 3;

  uint32_t state = kHoStarting;
  void *borrower = nullptr;
  bool awake = true;
  bool sleepFailed = false;
  uint32_t wakeRecoveries = 0;
  uint32_t glitchStreak = 0;
  uint32_t glitchReinits = 0;

  bool canInspect(void *token) const { return awake && token && token == borrower && state == kHoReleased; }
  bool canPoll() const { return awake && state == kHoDevice; }

  // Sleep-entry transition from running device mode: clean halt -> kHoStarting,
  // unconfirmed halt -> kHoUnsafe (eligible for bounded recovery on wake).
  bool onSleepPark(bool halted)
  {
    if (!canPoll()) return false;
    if (halted) {
      state = kHoStarting;
      sleepFailed = false;
    } else {
      state = kHoUnsafe;
      sleepFailed = true;
    }
    return halted;
  }

  void noteTakeoverFailed(bool fromSleep)
  {
    state = kHoFailed;
    if (fromSleep) sleepFailed = true;
  }

  void noteTakeoverOk()
  {
    state = kHoDevice;
    sleepFailed = false;
    wakeRecoveries = 0;
    glitchStreak = 0;
  }

  void notePollOk()
  {
    glitchStreak = 0;
  }

  // Handle a clock/role glitch while polling kHoDevice with bounded debounce and reinit
  // retries instead of permanently latching kHoUnsafe on a single transient glitch.
  GlitchAction notePollGlitch()
  {
    ++glitchStreak;
    if (glitchStreak < kMaxGlitchDebounce) return GlitchAction::debounce;
    glitchStreak = 0;
    if (glitchReinits < kMaxGlitchReinits) {
      ++glitchReinits;
      state = kHoStarting;
      return GlitchAction::reinit;
    }
    state = kHoUnsafe;
    return GlitchAction::unsafe;
  }

  // Handle a wedged gadget command timeout while polling kHoDevice: skip transient
  // debounce and move directly to kHoStarting for bounded soft-reset takeover() retries.
  GlitchAction noteWedged()
  {
    glitchStreak = 0;
    if (glitchReinits < kMaxGlitchReinits) {
      ++glitchReinits;
      state = kHoStarting;
      return GlitchAction::reinit;
    }
    state = kHoUnsafe;
    return GlitchAction::unsafe;
  }

  // Wake transition: allow bounded re-initialization back into kHoStarting -> takeover()
  // after an unconfirmed halt (kHoUnsafe) or a sleep-transition failure (kHoFailed && sleepFailed).
  // Never interferes with a borrower's loan or loops past kMaxWakeRecoveries.
  WakeRecovery onWake()
  {
    glitchStreak = 0;
    glitchReinits = 0;
    if (borrower || state == kHoReleased || state == kHoOff) return WakeRecovery::none;
    const bool recoverable = state == kHoUnsafe || (state == kHoFailed && sleepFailed);
    if (!recoverable) return WakeRecovery::none;
    if (wakeRecoveries >= kMaxWakeRecoveries) return WakeRecovery::exhausted;
    ++wakeRecoveries;
    state = kHoStarting;
    return WakeRecovery::recovered;
  }

  template<class Halt, class Start>
  bool request(uint32_t ask, void *token, Halt halt, Start start)
  {
    if (ask == kAskState || ask == kAskCancel) return !borrower || token == borrower;
    if (!awake || !token) return false;
    if (handoffDecide(state, ask) == HandoffDo::release) {
      state = kHoReleasing;
      if (!halt()) {
        state = kHoUnsafe;
        return true;
      }
      borrower = token;
      state = kHoReleased;
      return true;
    }
    if (ask != kAskReclaim || state != kHoReleased || token != borrower) return false;
    state = kHoReclaiming;
    borrower = nullptr;
    if (start()) noteTakeoverOk();
    else state = kHoFailed;
    return true;
  }
};

template<class Hal, class Controller>
bool parkDevice(Hal &hal, Controller &controller)
{
  using namespace dwc3;
  if (!hal.clocked() || !controller.deviceRole()) return false;
  hal.wr(GEVNTSIZ, hal.rd(GEVNTSIZ) | GEVNTSIZ_INTMASK);
  hal.barrier();
  if (!controller.halt(100) || !hal.clocked() || !controller.deviceRole()) return false;
  hal.barrier();
  return (hal.rd(GEVNTSIZ) & GEVNTSIZ_INTMASK) && !(hal.rd(DCTL) & DCTL_RUN_STOP) &&
         (hal.rd(DSTS) & DSTS_DEVCTRLHLT);
}

inline bool validDomain(const DomainInfo &d, uint32_t faults)
{
  return d.version == 1 && d.state == uint32_t(DomainState::ready) && d.table &&
         !(d.table & 4095) && d.slot < 128 && d.bank < 128 && !(d.fsr & faults);
}
} // namespace pianousb
