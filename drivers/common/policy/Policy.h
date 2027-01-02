// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable policy state machine for Xiaomi Pad 7 Pro (muyu) power-key / display-blank / sleep coordination.
// No kernel headers: unit-tested directly on host under ASan + UBSan.
#ifndef SM8750_POLICY_POLICY_H
#define SM8750_POLICY_POLICY_H

#include <stdint.h>

namespace sm8750policy {

enum class Lid : uint8_t { unknown, open, closed };
enum class Screen : uint8_t { unknown, on, off };
enum class Power : uint8_t { unknown, battery, external };
enum class Close : uint8_t { none, sleep, lock };
enum class Key : uint8_t { passThrough, sleep, wakeDisplay, blankDisplay, unblankDisplay, suppress };
enum class WakeReason : uint8_t {
  none,
  aborted,
  powerKey,
  lid,
  usb,
  volumeDown,
  timer,
  irq,
  keyboard,
  cancelled,
  unknown,
};

constexpr uint32_t kWakePowerKey = 1u;
constexpr uint32_t kWakeLid = 1u << 1;
constexpr uint32_t kSleepNow = 1u << 0;
constexpr uint32_t kClamshellClosed = 1u << 4;
constexpr uint32_t kDisableClamshell = 1u << 6;
constexpr uint32_t kEnableClamshell = 1u << 7;
constexpr uint32_t kClamshellOpened = 1u << 10;
constexpr uint32_t kSetValue = 1u << 16;
constexpr uint32_t kSetAcAdaptorConnected = 1u << 18;
constexpr uint32_t kLongPressMs = 600u;
constexpr uint32_t kPostWakePowerKeyDedupMs = 1500u;
constexpr uint32_t kWakeRetryMax = 2u;
constexpr uint32_t kWakeRetryDelayMs = 30u;

// In-flight sleep-cancel & instant double-tap power-key wake timestamp gates (s8e PR #16).
constexpr uint64_t kSleepCancelWindowMs = 45000ULL;
constexpr uint64_t kSleepWillSleepWindowMs = 5000ULL;
constexpr uint64_t kDoubleTapPowerKeyMs = 1500ULL;
constexpr uint64_t kUserWakeSleepGuardMs = 500ULL;
constexpr uint64_t kUserWakeDebounceMs = 250ULL;

// macOS loginwindow ignores a power button press shorter than ~350 ms; stretch brief taps to 420 ms.
constexpr uint32_t kPowerBtnStretchMs = 420u;

// Wake anti-flash gate: keep backlight dark until 2 new display frames are presented (or timeout).
constexpr uint32_t kWakeAntiFlashFrames = 2u;
constexpr uint64_t kWakeAntiFlashTimeoutMs = 1500ULL;
constexpr uint64_t kWakeAntiFlashBlindMs = 600ULL;

// Centralized macOS PMSettingController power policy (mirrors IOPMrootDomain keys).
enum PowerMode : uint32_t {
  kPowerModeAuto = 0u,
  kPowerModeLow = 1u,
  kPowerModeHigh = 2u,
};

constexpr uint32_t kPmBitWakeOnClamshell = 1u << 0;
constexpr uint32_t kPmBitWakeOnAc = 1u << 1;
constexpr uint32_t kPmBitDisplayDim = 1u << 2;
constexpr uint32_t kPmBitSilentRunning = 1u << 3;
constexpr uint32_t kPmBitProMode = 1u << 4;
constexpr uint32_t kPmBitAcConnected = 1u << 5;
constexpr uint32_t kPmSettingsDefault = kPmBitWakeOnClamshell | kPmBitWakeOnAc | kPmBitDisplayDim;

inline bool isValidPowerMode(uint32_t mode)
{
  return mode <= kPowerModeHigh;
}

inline uint32_t effectivePowerMode(uint32_t userMode, bool userOverride, uint32_t mask)
{
  if (userOverride && isValidPowerMode(userMode)) return userMode;
  if (mask & kPmBitSilentRunning) return kPowerModeLow;
  if (mask & kPmBitProMode) return kPowerModeHigh;
  return kPowerModeAuto;
}

struct PowerPolicyState {
  uint32_t mask = kPmSettingsDefault;
  uint32_t userMode = kPowerModeAuto;
  bool userOverride = false;
  uint32_t effectiveMode = kPowerModeAuto;
  uint32_t settingUpdates = 0u;

  bool applySetting(uint32_t bit, bool enabled)
  {
    if (enabled) mask |= bit;
    else mask &= ~bit;
    ++settingUpdates;
    if (bit != kPmBitSilentRunning && bit != kPmBitProMode) return false;
    const uint32_t next = effectivePowerMode(userMode, userOverride, mask);
    if (next == effectiveMode) return false;
    effectiveMode = next;
    return true;
  }

  bool setUserMode(uint32_t mode)
  {
    if (!isValidPowerMode(mode)) return false;
    userMode = mode;
    userOverride = true;
    const uint32_t next = effectivePowerMode(userMode, userOverride, mask);
    if (next == effectiveMode) return false;
    effectiveMode = next;
    return true;
  }

  bool setAcConnected(bool connected)
  {
    if (connected) mask |= kPmBitAcConnected;
    else mask &= ~kPmBitAcConnected;
    return true;
  }
};

struct PowerButtonStretch {
  bool physicalDown = false;
  bool outDown = false;
  uint64_t holdUntilMs = 0ULL;

  void cancel()
  {
    physicalDown = false;
    outDown = false;
    holdUntilMs = 0ULL;
  }

  // Feed current physical button level and swallow flag. Returns stretched output level.
  bool update(bool physicalPower, bool swallow, uint64_t nowMs)
  {
    physicalDown = physicalPower;
    if (swallow) {
      cancel();
      return false;
    }
    if (physicalPower && !outDown) {
      outDown = true;
      holdUntilMs = nowMs + kPowerBtnStretchMs;
    } else if (!physicalPower && outDown) {
      if (holdUntilMs != 0ULL && nowMs < holdUntilMs) {
        return true;
      }
      outDown = false;
      holdUntilMs = 0ULL;
    }
    return outDown;
  }

  // Returns true if the caller must keep a release timer armed until holdUntilMs.
  bool needsReleaseTimer() const
  {
    return outDown && !physicalDown && holdUntilMs != 0ULL;
  }

  // Returns true when an expired timer should emit the synthetic release edge.
  bool tick(uint64_t nowMs)
  {
    if (!needsReleaseTimer() || nowMs < holdUntilMs) return false;
    outDown = false;
    holdUntilMs = 0ULL;
    return true;
  }
};

// Wrap-safe readiness check for the 2-frame wake anti-flash gate.
inline bool wakeAntiFlashReady(bool counted, uint32_t framesAtWake, uint32_t framesNow, uint64_t msSinceWake)
{
  if (!counted) return msSinceWake >= kWakeAntiFlashBlindMs;
  return static_cast<uint32_t>(framesNow - framesAtWake) >= kWakeAntiFlashFrames ||
         msSinceWake >= kWakeAntiFlashTimeoutMs;
}

struct WakeAntiFlashGate {
  bool armed = false;
  bool counted = false;
  uint32_t framesAtWake = 0u;
  uint64_t wakeMs = 0ULL;

  void arm(bool hasCounter, uint32_t framesNow, uint64_t nowMs)
  {
    armed = true;
    counted = hasCounter;
    framesAtWake = framesNow;
    wakeMs = nowMs;
  }

  void cancel()
  {
    armed = false;
    counted = false;
    framesAtWake = 0u;
    wakeMs = 0ULL;
  }

  // Returns true exactly once when the backlight is allowed to unblank.
  bool poll(bool hasCounter, uint32_t framesNow, uint64_t nowMs)
  {
    if (!armed) return false;
    const uint64_t elapsed = (nowMs >= wakeMs) ? (nowMs - wakeMs) : 0ULL;
    const bool useCounted = counted && hasCounter;
    if (!wakeAntiFlashReady(useCounted, framesAtWake, framesNow, elapsed)) return false;
    cancel();
    return true;
  }
};

struct WakeRetryState {
  bool pending = false;
  uint32_t retries = 0u;
  uint64_t nextRetryMs = 0u;

  void armNewWake()
  {
    pending = true;
    retries = 0u;
    nextRetryMs = 0u;
  }

  void clear()
  {
    pending = false;
    retries = 0u;
    nextRetryMs = 0u;
  }

  bool due(uint64_t nowMs) const { return pending && nowMs >= nextRetryMs; }

  // Called after systemWake() returns. Returns true when caller should schedule a
  // delayed retry after kWakeRetryDelayMs ms because suspends had not bumped yet.
  bool onResult(bool staleSuspend, uint64_t nowMs)
  {
    if (!staleSuspend) {
      clear();
      return false;
    }
    if (retries < kWakeRetryMax) {
      ++retries;
      pending = true;
      nextRetryMs = nowMs + kWakeRetryDelayMs;
      return true;
    }
    clear();
    return false;
  }
};

// Verified SM8635 (muyu-live-fdt.dtb xiaomi_hall + tlmm: pinctrl@f000000, tile +0x100000):
//   lid_hall   = GPIO 99  (0x63), GPIO_ACTIVE_LOW (0x01), SMP2P mi_hall_lid
//   table_hall = GPIO 100 (0x64), GPIO_ACTIVE_LOW (0x01), SMP2P mi_hall_table
constexpr uint64_t kTlmmBase = 0x0f100000ULL;
constexpr uint64_t kTlmmPinStride = 0x1000ULL;
constexpr uint32_t kTlmmInOutOffset = 0x04u;
constexpr uint32_t kLidHallGpio = 99u;
constexpr uint32_t kTableHallGpio = 100u;

// Adaptive dual-Hall polling cadence (replaces unconditional 4 Hz polling when idle/asleep):
//   - 0 ms while system is asleep (thread parks on lock with zero timer wakeups)
//   - 250 ms burst for 5 s after any Hall edge or wake
//   - 2000 ms while display is off or blanked
//   - 1000 ms steady-state while display is on
constexpr uint32_t kLidPollFastMs = 250u;
constexpr uint32_t kLidPollIdleMs = 1000u;
constexpr uint32_t kLidPollBlankedMs = 2000u;
constexpr uint64_t kLidPollFastHoldMs = 5000ULL;

inline uint32_t lidPollIntervalMs(bool systemAsleep, bool displayOffOrBlanked,
                                  bool seenEdge, uint64_t msSinceEdge)
{
  if (systemAsleep) return 0u;
  if (seenEdge && msSinceEdge < kLidPollFastHoldMs) return kLidPollFastMs;
  return displayOffOrBlanked ? kLidPollBlankedMs : kLidPollIdleMs;
}

inline Lid decodeHallActiveLow(uint32_t inOutReg)
{
  return (inOutReg & 1u) == 0u ? Lid::closed : Lid::open;
}

inline bool decodeTableFoldedActiveLow(uint32_t inOutReg)
{
  return (inOutReg & 1u) == 0u;
}

// Effective lid closure respects muyu's dual-Hall sensor (table_hall folded flat behind tablet suppresses lid close).
inline bool isEffectiveLidClosed(bool lidEnabled, Lid lid, bool tableClosed)
{
  return lidEnabled && (lid == Lid::closed) && !tableClosed;
}

// On kIOMessageSystemWillSleep: clear stale fCancelWakePending unless a user wake was asked recently.
inline bool shouldClearCancelWakeOnWillSleep(uint64_t wakeAskedMs, uint64_t nowMs)
{
  return wakeAskedMs == 0ULL || nowMs < wakeAskedMs || (nowMs - wakeAskedMs) > kSleepWillSleepWindowMs;
}

// On kIOMessageSystemWillSleep: overwrite fSleepEnterMs unconditionally for non-power-key sleep
// (clamshell, idle, Apple menu) so stale pre-sleep wake timestamps never falsely cancel it.
// For a recent power-key kSleepNow (<= 5 s), preserve the earlier kSleepNow stamp via CAS-from-0.
inline bool shouldOverwriteSleepEnterOnWillSleep(uint64_t sleepAskedMs, uint64_t nowMs)
{
  return sleepAskedMs == 0ULL || nowMs < sleepAskedMs || (nowMs - sleepAskedMs) > kSleepWillSleepWindowMs;
}

// On user wake: attempt piano-sleep-cancel when display is off or a sleep transition is recent (< 45 s).
inline bool shouldCancelSleepOnUserWake(Screen screen, uint64_t sleepEnterMs, uint64_t sleepAskedMs, uint64_t nowMs)
{
  const uint64_t sleepRefMs = sleepEnterMs ? sleepEnterMs : sleepAskedMs;
  return screen == Screen::off ||
         (sleepRefMs != 0ULL && nowMs >= sleepRefMs && (nowMs - sleepRefMs) < kSleepCancelWindowMs);
}

// In setPowerState(kOff): cancel in-flight suspend ONLY when a user wake was requested AFTER this
// sleep transition began (wakeMs >= sleepEnterMs) and the lid is not effectively closed.
inline bool shouldCancelSleepInPowerOff(bool act, bool lidEnabled, Lid lid, bool tableClosed,
                                        uint64_t sleepEnterMs, uint64_t wakeMs, uint64_t nowMs)
{
  if (!act || isEffectiveLidClosed(lidEnabled, lid, tableClosed)) return false;
  if (sleepEnterMs == 0ULL || wakeMs == 0ULL) return false;
  return wakeMs >= sleepEnterMs && nowMs >= wakeMs && (nowMs - wakeMs) < kSleepCancelWindowMs;
}

// Double-tap power key within 1500 ms of kSleepNow (before display-off settles) is treated as Screen::off
// so it immediately wakes and cancels the in-flight sleep instead of issuing a second kSleepNow.
inline bool shouldTreatPowerKeyAsScreenOff(Screen screen, uint64_t sleepAskedMs, uint64_t wakeAskedMs, uint64_t nowMs)
{
  return screen == Screen::on && sleepAskedMs > wakeAskedMs &&
         nowMs >= sleepAskedMs && (nowMs - sleepAskedMs) < kDoubleTapPowerKeyMs;
}

// Gate external "piano-policy-user-wake" requests (e.g. keyboard/touchpad wake):
// require display off (or blanked), lid not closed, >= 500 ms post-sleep guard, and >= 250 ms debounce.
inline bool shouldAcceptUserWake(bool lidEnabled, Lid lid, bool tableClosed, Screen screen, bool blanked,
                                 uint64_t sleepAskedMs, uint64_t wakeAskedMs, uint64_t nowMs)
{
  if (screen != Screen::off && !blanked) return false;
  if (isEffectiveLidClosed(lidEnabled, lid, tableClosed)) return false;
  if (sleepAskedMs != 0ULL && nowMs >= sleepAskedMs && (nowMs - sleepAskedMs) < kUserWakeSleepGuardMs) return false;
  if (wakeAskedMs != 0ULL && nowMs >= wakeAskedMs && (nowMs - wakeAskedMs) < kUserWakeDebounceMs) return false;
  return true;
}

struct Config {
  bool act = false;             // piano-policy=2 (1: log decisions only)
  bool powerKey = true;         // piano-policy-powerkey=1
  bool blankOnNoSleep = true;   // piano-policy-blank=1: toggle backlight + touch + display blank when !sleepOn
  bool lid = false;             // sm8750-policy-lid=0|1: dual Hall lid close/open policy (Sm8750Policy default 1; =0 disables)
};

struct Inputs {
  Lid lid = Lid::unknown;
  bool tableClosed = false;     // table_hall (GPIO 100) folded flat behind tablet suppresses lid sleep
  Screen screen = Screen::unknown;
  Power power = Power::unknown;
  bool sleepOn = false;
  uint32_t wakeMask = 0u;
  bool blanked = false;
};

enum class Kind : uint8_t { root, userActive, backlightBlank, touchBlank, displayPower };

struct Action {
  Kind kind;
  uint32_t value;
  const char *why;
};

struct Actions {
  static constexpr unsigned kMax = 12u;
  Action a[kMax]{};
  unsigned n = 0u;

  void add(Kind k, uint32_t v, const char *why)
  {
    if (n < kMax) a[n++] = Action{k, v, why};
  }
};

class Engine {
 public:
  explicit Engine(const Config &c) : c_(c) {}
  const Config &config() const { return c_; }
  bool seenOpen() const { return seenOpen_; }
  bool lidBlanked() const { return lidBlanked_; }

  Key powerKey(const Inputs &in, uint32_t heldMs, Actions &out, const char **why, uint64_t nowMs = 0u) const
  {
    out.n = 0u;
    if (!c_.act) {
      *why = "piano-policy=1: decisions only";
      return Key::passThrough;
    }
    if (!c_.powerKey) {
      *why = "piano-policy-powerkey=0";
      return Key::passThrough;
    }
    if (heldMs >= kLongPressMs) {
      *why = "long press stays macOS's";
      return Key::passThrough;
    }
    if (hasLastPowerKeyWake_ && nowMs >= lastPowerKeyWakeMs_ &&
        (nowMs - lastPowerKeyWakeMs_) < kPostWakePowerKeyDedupMs && !in.blanked) {
      *why = "duplicate power key within post-wake dedup window";
      return Key::suppress;
    }
    if (in.screen == Screen::off) {
      if (in.blanked) {
        out.add(Kind::backlightBlank, 0u, "display wake");
        out.add(Kind::touchBlank, 0u, "display wake");
      }
      // Re-evaluate GOP even when macOS already voted ON but the panel
      // exhausted its retries. A live display coalesces this request.
      out.add(Kind::displayPower, 1u, "display wake");
      out.add(Kind::userActive, 0u, "power key");
      *why = "display is off: wake it";
      return Key::wakeDisplay;
    }
    if (in.sleepOn) {
      out.add(Kind::root, kSleepNow, "power key");
      *why = in.screen == Screen::on ? "display on, system sleep on: sleep now"
                                     : "display state unknown, system sleep on: sleep now";
      return Key::sleep;
    }
    if (c_.blankOnNoSleep) {
      if (in.blanked) {
        out.add(Kind::backlightBlank, 0u, "power key unblank");
        out.add(Kind::touchBlank, 0u, "power key unblank");
        out.add(Kind::displayPower, 1u, "power key unblank");
        out.add(Kind::userActive, 0u, "power key unblank");
        *why = "sleep disabled, unblanking backlight, touch, and display";
        return Key::unblankDisplay;
      }
      out.add(Kind::backlightBlank, 1u, "power key blank");
      out.add(Kind::touchBlank, 1u, "power key blank");
      out.add(Kind::displayPower, 0u, "power key blank");
      *why = "sleep disabled, blanking backlight, touch, and display";
      return Key::blankDisplay;
    }
    *why = "no system sleep and blanking disabled: macOS's own power key";
    return Key::passThrough;
  }

  // Handle a completed s2idle system wake (kIOMessageSystemHasPoweredOn).
  // Fires requestUserActive immediately for interactive power-key / lid-open wakes
  // without waiting for PianoInput to observe a fresh button edge, and arms a brief
  // dedup window so a trailing/duplicate power-key edge cannot immediately re-sleep.
  bool systemWake(const Inputs &in, WakeReason reason, uint64_t nowMs, uint32_t suspends, bool hasSuspends,
                  Actions &out, const char **why, bool *outStaleSuspend = nullptr, bool promoted = false)
  {
    out.n = 0u;
    if (outStaleSuspend) *outStaleSuspend = false;
    if (!c_.act) {
      *why = "sm8750-policy=1: decisions only";
      return false;
    }
    if (hasSuspends && suspends != 0u && suspends == lastWakeSuspends_) {
      if (outStaleSuspend) *outStaleSuspend = true;
      *why = "duplicate notification for same suspend";
      return false;
    }
    if (hasSuspends && suspends != 0u) lastWakeSuspends_ = suspends;

    const auto restoreBlankedDisplay = [&]() {
      if (in.blanked) {
        out.add(Kind::displayPower, 1u, "resume policy-blanked display");
        out.add(Kind::touchBlank, 0u, "resume touch");
        out.add(Kind::backlightBlank, 0u, "resume backlight");
      }
    };
    const bool effectiveClosed = c_.lid && (in.lid == Lid::closed) && !in.tableClosed;
    if (reason == WakeReason::powerKey) {
      if (effectiveClosed) {
        hasLastPowerKeyWake_ = false;
        *why = "power-key wake while lid closed: stay dark";
        return false;
      }
      hasLastPowerKeyWake_ = true;
      lastPowerKeyWakeMs_ = nowMs;
      restoreBlankedDisplay();
      if (!promoted) out.add(Kind::userActive, 0u, "piano.power-key");
      *why = "s2idle wake by power-key";
      return true;
    }

    // Clear any stale post-wake dedup window from an earlier cycle because
    // mach_absolute_time() does not advance while suspended in s2idle.
    hasLastPowerKeyWake_ = false;
    if (reason == WakeReason::lid) {
      if (effectiveClosed) {
        *why = "lid wake while lid closed: stay dark";
        return false;
      }
      restoreBlankedDisplay();
      if (!promoted) out.add(Kind::userActive, 0u, "piano.lid");
      *why = "s2idle wake by lid open";
      return true;
    }

    *why = "non-interactive wake reason: stay dark";
    return false;
  }

  // Dual Hall lid coordination (only active when sm8750-policy-lid=1 and act=true).
  Close stepLid(const Inputs &in, Actions &out, const char **why)
  {
    out.n = 0u;
    if (!c_.act) {
      *why = "sm8750-policy=1: decisions only";
      return Close::none;
    }
    if (!c_.lid) {
      *why = "sm8750-policy-lid=0: lid disabled";
      return Close::none;
    }
    if (in.lid == Lid::unknown) {
      *why = "hall reading unknown";
      return Close::none;
    }
    if (in.lid == Lid::open) seenOpen_ = true;

    const bool effectiveClosed = (in.lid == Lid::closed) && !in.tableClosed;
    bool allowSleep = false;
    if (in.tableClosed) {
      *why = "table_hall folded back: suppress lid close";
    } else if (in.power == Power::external) {
      *why = "external power: lock only";
    } else if (in.power == Power::unknown) {
      *why = "power source unknown: lock only";
    } else if (!in.sleepOn) {
      *why = "no system sleep: lock/blank only";
    } else if (!(in.wakeMask & kWakeLid)) {
      *why = "lid wake bit not armed: lock only";
    } else if (!seenOpen_) {
      *why = "lid not seen open since boot: lock only";
    } else {
      allowSleep = true;
      *why = "on battery with lid wake armed: sleep";
    }

    if (!allowSleep && clamshell_ == 1) {
      out.add(Kind::root, kDisableClamshell, *why);
      clamshell_ = 0;
    } else if (!allowSleep && clamshell_ < 0) {
      out.add(Kind::root, kDisableClamshell, *why);
      clamshell_ = 0;
    }

    // Report reopening before AC / clamshell re-evaluation so wake sees the open lid first.
    if (lid_ == 1 && !effectiveClosed) {
      out.add(Kind::root, kClamshellOpened, "lid open");
      if (lidBlanked_) {
        out.add(Kind::backlightBlank, 0u, "lid open unblank");
        out.add(Kind::touchBlank, 0u, "lid open unblank");
        out.add(Kind::displayPower, 1u, "lid open unblank");
        lidBlanked_ = false;
      }
      out.add(Kind::userActive, 0u, "lid open");
      lid_ = 0;
    }

    if (in.power != Power::unknown) {
      const int ac = in.power == Power::external ? 1 : 0;
      if (ac_ != ac) {
        out.add(Kind::root, kSetAcAdaptorConnected | (ac ? kSetValue : 0u), ac ? "external power" : "on battery");
        ac_ = ac;
      }
    }

    if (allowSleep && clamshell_ != 1) {
      out.add(Kind::root, kEnableClamshell, *why);
      clamshell_ = 1;
    }

    const int closedInt = effectiveClosed ? 1 : 0;
    if (lid_ != closedInt) {
      out.add(Kind::root, closedInt ? kClamshellClosed : kClamshellOpened, closedInt ? *why : "lid open");
      if (closedInt && !allowSleep && !in.sleepOn && c_.blankOnNoSleep && !in.blanked) {
        out.add(Kind::backlightBlank, 1u, "lid close blank");
        out.add(Kind::touchBlank, 1u, "lid close blank");
        out.add(Kind::displayPower, 0u, "lid close blank");
        lidBlanked_ = true;
      }
      lid_ = closedInt;
    }

    return allowSleep ? Close::sleep : Close::lock;
  }

 private:
  Config c_;
  bool seenOpen_ = false;
  bool lidBlanked_ = false;
  bool hasLastPowerKeyWake_ = false;
  uint64_t lastPowerKeyWakeMs_ = 0u;
  uint32_t lastWakeSuspends_ = 0u;
  int ac_ = -1;
  int clamshell_ = -1;
  int lid_ = -1;
};

inline bool strEq(const char *a, const char *b)
{
  if (!a || !b) return false;
  while (*a && *b && *a == *b) {
    ++a;
    ++b;
  }
  return *a == '\0' && *b == '\0';
}

inline bool isWakeDelim(char ch)
{
  return ch == '\0' || ch == ',' || ch == ';' || ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == ')';
}

// Parse a wake reason name from either IOPMrootDomain ("piano.power-key", "power-key")
// or machdep.piano_sleep's "last <N> ms by <name>" field.
inline WakeReason parseWakeReasonName(const char *s)
{
  if (!s) return WakeReason::unknown;
  while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') ++s;
  if (!*s) return WakeReason::unknown;
  static const char kPrefix[] = "piano.";
  unsigned i = 0u;
  while (kPrefix[i] && s[i] == kPrefix[i]) ++i;
  if (!kPrefix[i]) s += i;
  if (strEq(s, "none")) return WakeReason::none;
  if (strEq(s, "aborted")) return WakeReason::aborted;
  if (strEq(s, "power-key")) return WakeReason::powerKey;
  if (strEq(s, "lid")) return WakeReason::lid;
  if (strEq(s, "usb")) return WakeReason::usb;
  if (strEq(s, "volume-down")) return WakeReason::volumeDown;
  if (strEq(s, "timer")) return WakeReason::timer;
  if (strEq(s, "irq")) return WakeReason::irq;
  if (strEq(s, "keyboard")) return WakeReason::keyboard;
  if (strEq(s, "cancelled")) return WakeReason::cancelled;
  return WakeReason::unknown;
}

// Extract the last suspend count and exact wake reason from machdep.piano_sleep:
//   "...; suspends <N> (aborted <A>), last <M> ms by <reason>, ..."
// Never reads the cumulative "wakes: power-key <C>" counters so a timer/aborted wake
// after an earlier power-key wake is never misclassified as power-key.
inline void parseSleepLastWake(const char *s, WakeReason *reason, uint32_t *suspends = nullptr,
                               bool *hasSuspends = nullptr, bool *hasLastBy = nullptr)
{
  if (reason) *reason = WakeReason::none;
  if (suspends) *suspends = 0u;
  if (hasSuspends) *hasSuspends = false;
  if (hasLastBy) *hasLastBy = false;
  if (!s) return;

  if (suspends && hasSuspends) {
    static const char kSuspends[] = "suspends ";
    for (const char *p = s; *p; ++p) {
      if (p != s && !isWakeDelim(p[-1])) continue;
      unsigned i = 0u;
      while (kSuspends[i] && p[i] == kSuspends[i]) ++i;
      if (kSuspends[i]) continue;
      const char *q = p + i;
      uint32_t v = 0u;
      bool gotDigit = false;
      bool overflow = false;
      for (; *q >= '0' && *q <= '9'; ++q) {
        const uint32_t d = uint32_t(*q - '0');
        if (v > (UINT32_MAX - d) / 10u) {
          overflow = true;
          break;
        }
        gotDigit = true;
        v = v * 10u + d;
      }
      if (gotDigit && !overflow && isWakeDelim(*q)) {
        *suspends = v;
        *hasSuspends = true;
        break;
      }
    }
  }

  if (!reason && !hasLastBy) return;
  static const char kLast[] = "last ";
  static const char kMsBy[] = " ms by ";
  for (const char *p = s; *p; ++p) {
    if (p != s && !isWakeDelim(p[-1])) continue;
    unsigned i = 0u;
    while (kLast[i] && p[i] == kLast[i]) ++i;
    if (kLast[i]) continue;
    const char *q = p + i;
    bool gotDigit = false;
    while (*q >= '0' && *q <= '9') {
      gotDigit = true;
      ++q;
    }
    if (!gotDigit) continue;
    unsigned j = 0u;
    while (kMsBy[j] && q[j] == kMsBy[j]) ++j;
    if (kMsBy[j]) continue;
    const char *r = q + j;
    char tok[32]{};
    unsigned n = 0u;
    while (!isWakeDelim(r[n]) && n + 1u < sizeof(tok)) {
      tok[n] = r[n];
      ++n;
    }
    if (!isWakeDelim(r[n])) {
      if (hasLastBy) *hasLastBy = true;
      if (reason) *reason = WakeReason::unknown;
      return;
    }
    if (n == 0u) {
      if (reason) *reason = WakeReason::none;
      return;
    }
    tok[n] = '\0';
    if (hasLastBy) *hasLastBy = true;
    if (reason) *reason = parseWakeReasonName(tok);
    return;
  }
}

inline bool containsToken(const char *s, const char *needle)
{
  if (!s || !needle || !*needle) return false;
  for (const char *p = s; *p; ++p) {
    unsigned i = 0u;
    while (needle[i] && p[i] == needle[i]) ++i;
    if (!needle[i]) return true;
  }
  return false;
}

// Parse machdep.piano_sleep string ("on; state 1, ..., wake mask 0x13, ..." or "off; ...").
// When an "on;" string omits "wake mask ", derive kWakePowerKey if "power-key" or "pdc=1" appears.
inline void parseSleep(const char *s, bool *on, uint32_t *mask, bool *hasExplicitMask = nullptr)
{
  *on = false;
  *mask = 0u;
  if (hasExplicitMask) *hasExplicitMask = false;
  if (!s) return;
  while (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') ++s;
  *on = s[0] == 'o' && s[1] == 'n' && s[2] == ';';
  static const char kKey[] = "wake mask ";
  for (const char *p = s; *p; ) {
    unsigned i = 0u;
    while (kKey[i] && p[i] == kKey[i]) ++i;
    if (kKey[i]) {
      ++p;
      continue;
    }
    p += i;
    if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) p += 2;
    uint32_t v = 0u;
    bool gotDigit = false;
    bool overflow = false;
    for (;; ++p) {
      const char ch = *p;
      const int d = (ch >= '0' && ch <= '9')   ? (ch - '0')
                    : (ch >= 'a' && ch <= 'f') ? (ch - 'a' + 10)
                    : (ch >= 'A' && ch <= 'F') ? (ch - 'A' + 10)
                                               : -1;
      if (d < 0) break;
      if (overflow || v > UINT32_MAX / 16u) {
        overflow = true;
        continue;
      }
      gotDigit = true;
      v = v * 16u + uint32_t(d);
    }
    if (overflow || !gotDigit) {
      if (!*p) break;
      continue;
    }
    if (*p && *p != ',' && *p != ';' && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != ')') {
      continue;
    }
    *mask = v;
    if (hasExplicitMask) *hasExplicitMask = true;
    return;
  }
  if (*on && (containsToken(s, "power-key") || containsToken(s, "pdc=1"))) {
    *mask = kWakePowerKey;
  }
}

enum class SleepSource : uint8_t { kernel, bootArgs, absent, unreadable };
constexpr int kErrPerm = 1, kErrNoEnt = 2, kErrNoMem = 12;

inline SleepSource resolveSleep(int err, const char *s, uint32_t argSleep, uint32_t argWake, bool *on, uint32_t *mask)
{
  if (err == 0) {
    bool hasExplicitMask = false;
    parseSleep(s, on, mask, &hasExplicitMask);
    if (*on && !hasExplicitMask && *mask == 0u) {
      *mask = argWake ? argWake : kWakePowerKey;
    }
    return SleepSource::kernel;
  }
  parseSleep(nullptr, on, mask);
  if (err == kErrNoEnt) return SleepSource::absent;
  if (err != kErrPerm) return SleepSource::unreadable;
  *on = argSleep == 1u;
  *mask = *on ? (argWake ? argWake : kWakePowerKey) : kWakePowerKey;
  return SleepSource::bootArgs;
}

// Retry querying machdep.sm8750_sleep / machdep.piano_sleep lazily only while
// the previous read failed with absent/unreadable. Once the kernel itself has
// answered (including an explicit "off;"), stop retrying until forced so we do
// not repeatedly re-read the sysctl on every refresh or status read.
inline bool shouldRetrySleepQuery(SleepSource src, bool sleepOn, uint32_t argSleep)
{
  (void)sleepOn;
  (void)argSleep;
  return src == SleepSource::absent || src == SleepSource::unreadable;
}

inline const char *screenName(Screen s) { return s == Screen::on ? "on" : s == Screen::off ? "off" : "unknown"; }
inline const char *powerName(Power p)
{
  return p == Power::external ? "external power" : p == Power::battery ? "battery" : "unknown";
}
inline const char *keyName(Key k)
{
  switch (k) {
    case Key::passThrough: return "passThrough";
    case Key::sleep: return "sleep";
    case Key::wakeDisplay: return "wakeDisplay";
    case Key::blankDisplay: return "blankDisplay";
    case Key::unblankDisplay: return "unblankDisplay";
    case Key::suppress: return "suppress";
  }
  return "?";
}
inline const char *wakeReasonName(WakeReason r)
{
  switch (r) {
    case WakeReason::none: return "none";
    case WakeReason::aborted: return "aborted";
    case WakeReason::powerKey: return "power-key";
    case WakeReason::lid: return "lid";
    case WakeReason::usb: return "usb";
    case WakeReason::volumeDown: return "volume-down";
    case WakeReason::timer: return "timer";
    case WakeReason::irq: return "irq";
    case WakeReason::keyboard: return "keyboard";
    case WakeReason::cancelled: return "cancelled";
    case WakeReason::unknown: return "unknown";
  }
  return "unknown";
}

}  // namespace sm8750policy
#endif
