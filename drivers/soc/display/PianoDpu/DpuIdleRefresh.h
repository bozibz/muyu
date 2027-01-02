// SPDX-License-Identifier: BSD-2-Clause-Patent
// PianoDpu S1: Default-OFF idle refresh-rate drop state machine (120 -> 60 / optional 30 Hz).
// Portable header (no kernel dependencies); host unit tests in tests/dpu_idle_refresh_host.cpp.
//
// Live Android `dumpsys display` on this exact Xiaomi Pad 7 Pro (muyu, CSOT O81 2136x3200)
// confirmed 7 seamless refresh modes in one group:
//   144.00002, 120.00001, 90.0, 60.000004, 50.0, 48.000004, 30.000002 Hz.
//
// Policy rules:
//   - Default OFF (enabled = false, boot-arg piano-dpu-idle-refresh=0). While disabled, target
//     rate always remains at baseHz (120 Hz).
//   - Drop 120 -> 60 Hz after idleTo60Ms of inactivity (no dirty frame, input, or cursor move).
//   - Optional 60 -> 30 Hz after idleTo30Ms when allow30Hz = true (default false; opt-in only).
//   - Instant return to 120 Hz on ANY dirty frame, input event, or cursor movement
//     (bypasses dwellMs on ramp-up by default so interaction never feels sluggish).
//   - Blink-only swaps (onBlinkSwap, e.g. blinking caret) do NOT wake from 60/30 Hz.
//   - Safety latch: onSwitchFailed() immediately targets baseHz (120 Hz) and disables the
//     state machine for the rest of the boot (matches DpuRefresh.h auto-revert contract).
//   - Power-mode hint (from userland/power-bridge -> kern.muyu_power_mode):
//       Auto (0) = configured policy
//       Low  (1) = shorter idle threshold (half, floor 250 ms); allows 30 Hz if allow30InLowPower
//       High (2) = optionally hold 120 Hz if hold120InHighPower = true
//
// Hardware register programming stays in DpuRefresh.h / DpuModeSwitch.h.
// Note: 120 <-> 60 Hz VFP-only switching (vtotal 2310 <-> 4620) is implemented in DpuRefresh.h.
// Extending VFP-only switching to 30 Hz (vtotal = 9240) and updating IOMFB VRR attributes in
// NativeGopDisplay/GopRefresh.h remain staged behind live-FDT/device qualification (see
//).
#pragma once

#include <stdint.h>

namespace pianodpu {
namespace idlerefresh {

enum PanelModeBit : uint32_t {
  kMode144 = 1u << 0,
  kMode120 = 1u << 1,
  kMode90  = 1u << 2,
  kMode60  = 1u << 3,
  kMode50  = 1u << 4,
  kMode48  = 1u << 5,
  kMode30  = 1u << 6,
};

struct PanelModeInfo {
  uint32_t hz;
  uint32_t bit;
  bool vfpOnlyFrom120;      // true if reachable by VFP lengthening at fixed 120 Hz htotal=572
  uint32_t vtotalAt572;     // expected vtotal at htotal=572 (0 if HFP/144-family mode)
  bool inRepoBoardTable;    // currently present in tools/build-support/dpu_board.py kModes[]
};

// All 7 modes confirmed by live Android `dumpsys display` on muyu (CSOT O81).
// All 7 are present in tools/build-support/dpu_board.py kModes[] aligned to DpuModes.h's 3 DCS rate groups;
// default policy stays OFF (piano-dpu-idle-refresh=0) and safe supportedMask={120, 60} pending live verification.
constexpr PanelModeInfo kPanelModes[] = {
  {144u, kMode144, false, 0u,    true},
  {120u, kMode120, true,  2310u, true},
  {90u,  kMode90,  false, 0u,    true},
  {60u,  kMode60,  true,  4620u, true},
  {50u,  kMode50,  true,  5544u, true},
  {48u,  kMode48,  false, 0u,    true},
  {30u,  kMode30,  true,  9240u, true},
};

constexpr uint32_t kConfirmedModeMask =
    kMode144 | kMode120 | kMode90 | kMode60 | kMode50 | kMode48 | kMode30;

constexpr uint32_t modeBitForHz(uint32_t hz) {
  for (const auto &m : kPanelModes) {
    if (m.hz == hz) return m.bit;
  }
  return 0u;
}

constexpr uint32_t vtotalFor120Family(uint32_t hz) {
  for (const auto &m : kPanelModes) {
    if (m.hz == hz && m.vfpOnlyFrom120) return m.vtotalAt572;
  }
  return 0u;
}

enum class State : uint8_t {
  Disabled = 0,
  Active120 = 1,
  Idle60 = 2,
  DeepIdle30 = 3,
  Suppressed = 4,
  Faulted = 5,
};

enum class Action : uint8_t {
  None = 0,
  SwitchNow = 1,
};

enum class WakeReason : uint8_t {
  None = 0,
  DirtyFrame = 1,
  Input = 2,
  Cursor = 3,
  Disabled = 4,
  Suppressed = 5,
  FaultRevert = 6,
  PowerMode = 7,
};

// Matches userland/power-bridge kern.muyu_power_mode encoding.
enum class PowerMode : uint8_t {
  Auto = 0,
  Low = 1,
  High = 2,
};

struct Config {
  bool enabled = false;             // DEFAULT OFF (opt-in via piano-dpu-idle-refresh=1)
  uint32_t baseHz = 120u;           // active interactive rate
  uint32_t idleHz = 60u;            // first idle drop tier
  uint32_t deepIdleHz = 30u;        // optional second idle drop tier
  bool allow30Hz = false;           // DEFAULT OFF: opt-in separately after 30 Hz DT verification
  bool allow30InLowPower = false;   // DEFAULT OFF: allow Low Power Mode to engage deepIdleHz
  bool hold120InHighPower = false;  // when true, High Power Mode pins baseHz
  bool cursorWakesTo120 = true;     // moving cursor wakes instantly to baseHz
  bool instantWakeBypassDwell = true; // ramp-up bypasses dwellMs for zero input latency
  uint32_t idleTo60Ms = 1000u;      // inactivity before 120 -> 60 Hz
  uint32_t idleTo30Ms = 4000u;      // total inactivity (from last activity) before 60 -> 30 Hz
  uint32_t dwellMs = 200u;          // minimum spacing between drops (and wakes if bypass=false)
  uint32_t supportedMask = kMode120 | kMode60; // safe default; add kMode30 only after verification
};

struct Decision {
  Action action = Action::None;
  uint32_t targetHz = 120u;
  State state = State::Disabled;
  WakeReason reason = WakeReason::None;
  uint64_t nextEvalMs = 0u;  // 0 = no timer needed (event-driven wake only)
};

struct Stats {
  uint64_t dropsTo60 = 0u;
  uint64_t dropsTo30 = 0u;
  uint64_t wakesTo120 = 0u;
  uint64_t wakesFromDirty = 0u;
  uint64_t wakesFromInput = 0u;
  uint64_t wakesFromCursor = 0u;
  uint64_t blinkSwapsIgnored = 0u;
  uint64_t switchesApplied = 0u;
  uint64_t switchesFailed = 0u;
};

class StateMachine {
 public:
  constexpr explicit StateMachine(const Config &cfg = Config()) : cfg_(cfg) {
    sanitizeConfig();
    currentHz_ = cfg_.baseHz;
    state_ = cfg_.enabled ? State::Active120 : State::Disabled;
  }

  constexpr const Config &config() const { return cfg_; }
  constexpr void updateConfig(const Config &cfg) {
    const bool keepEnabled = cfg_.enabled;
    cfg_ = cfg;
    cfg_.enabled = keepEnabled;
    sanitizeConfig();
  }
  constexpr State state() const { return state_; }
  constexpr uint32_t currentHz() const { return currentHz_; }
  constexpr PowerMode powerMode() const { return powerMode_; }
  constexpr bool suppressed() const { return suppressed_; }
  constexpr bool faulted() const { return faulted_; }
  constexpr const Stats &stats() const { return stats_; }

  constexpr void reset(uint64_t nowMs) {
    faulted_ = false;
    suppressed_ = false;
    powerMode_ = PowerMode::Auto;
    currentHz_ = cfg_.baseHz;
    lastActivityMs_ = nowMs;
    lastSwitchMs_ = nowMs;
    state_ = cfg_.enabled ? State::Active120 : State::Disabled;
    stats_ = Stats{};
  }

  // Enable or disable the state machine. If disabled while lowered, decide() returns SwitchNow -> baseHz.
  constexpr Decision setEnabled(bool enabled, uint64_t nowMs) {
    if (faulted_) {
      return currentHz_ < cfg_.baseHz ? makeSwitch(cfg_.baseHz, State::Faulted, WakeReason::FaultRevert)
                                      : Decision{Action::None, currentHz_, State::Faulted, WakeReason::None, 0u};
    }
    cfg_.enabled = enabled;
    if (!enabled) {
      state_ = State::Disabled;
      if (currentHz_ < cfg_.baseHz) {
        return makeSwitch(cfg_.baseHz, State::Disabled, WakeReason::Disabled);
      }
      return {Action::None, currentHz_, State::Disabled, WakeReason::None, 0u};
    }
    if (suppressed_) {
      state_ = State::Suppressed;
      return currentHz_ < cfg_.baseHz ? makeSwitch(cfg_.baseHz, State::Suppressed, WakeReason::Suppressed)
                                      : Decision{Action::None, currentHz_, State::Suppressed, WakeReason::None, 0u};
    }
    if (state_ == State::Disabled) {
      lastActivityMs_ = nowMs;
      state_ = stateForHz(currentHz_);
    }
    return decide(nowMs);
  }

  constexpr Decision setSuppressed(bool suppressed, uint64_t nowMs) {
    suppressed_ = suppressed;
    if (faulted_) {
      return currentHz_ < cfg_.baseHz ? makeSwitch(cfg_.baseHz, State::Faulted, WakeReason::FaultRevert)
                                      : Decision{Action::None, currentHz_, State::Faulted, WakeReason::None, 0u};
    }
    if (!cfg_.enabled) {
      return {Action::None, currentHz_, State::Disabled, WakeReason::None, 0u};
    }
    if (suppressed_) {
      state_ = State::Suppressed;
      if (currentHz_ < cfg_.baseHz) {
        return makeSwitch(cfg_.baseHz, State::Suppressed, WakeReason::Suppressed);
      }
      return {Action::None, currentHz_, State::Suppressed, WakeReason::None, 0u};
    }
    lastActivityMs_ = nowMs;
    state_ = stateForHz(currentHz_);
    return decide(nowMs);
  }

  constexpr Decision onPowerModeChanged(PowerMode mode, uint64_t nowMs) {
    powerMode_ = mode;
    if (faulted_ || !cfg_.enabled || suppressed_) {
      return {Action::None, currentHz_, state_, WakeReason::None, 0u};
    }
    if (mode == PowerMode::High && cfg_.hold120InHighPower && currentHz_ < cfg_.baseHz) {
      lastActivityMs_ = nowMs;
      return makeSwitch(cfg_.baseHz, State::Active120, WakeReason::PowerMode);
    }
    return decide(nowMs);
  }

  // Real content commit / dirty frame: wakes immediately to baseHz (120 Hz).
  constexpr Decision onDirtyFrame(uint64_t nowMs) {
    return onWakeEvent(nowMs, WakeReason::DirtyFrame);
  }

  // Input event (touch, pen, keyboard, trackpad, button): wakes immediately to baseHz (120 Hz).
  constexpr Decision onInputEvent(uint64_t nowMs) {
    return onWakeEvent(nowMs, WakeReason::Input);
  }

  // Cursor movement: wakes immediately to baseHz (120 Hz) when cursorWakesTo120 is true.
  constexpr Decision onCursorMove(uint64_t nowMs) {
    if (!cfg_.cursorWakesTo120) {
      return decide(nowMs);
    }
    return onWakeEvent(nowMs, WakeReason::Cursor);
  }

  // Low-frequency cosmetic swap (e.g. blinking caret): intentionally does NOT wake from idle.
  constexpr void onBlinkSwap() {
    ++stats_.blinkSwapsIgnored;
  }

  // Adopt a boot, manual or panel-wake rate without counting a policy switch.
  constexpr void observe(uint32_t hz, uint64_t nowMs) {
    currentHz_ = hz;
    lastActivityMs_ = nowMs;
    onSwitchApplied(hz, nowMs);
  }

  // Notify that the display pipeline actually latched `hz` at `nowMs`.
  constexpr void onSwitchApplied(uint32_t hz, uint64_t nowMs) {
    if (hz != currentHz_) {
      ++stats_.switchesApplied;
      if (hz == cfg_.baseHz && currentHz_ < cfg_.baseHz) {
        ++stats_.wakesTo120;
      } else if (hz == cfg_.idleHz && currentHz_ > cfg_.idleHz) {
        ++stats_.dropsTo60;
      } else if (hz == cfg_.deepIdleHz && currentHz_ > cfg_.deepIdleHz) {
        ++stats_.dropsTo30;
      }
    }
    currentHz_ = hz;
    lastSwitchMs_ = nowMs;
    if (faulted_) {
      state_ = State::Faulted;
    } else if (!cfg_.enabled) {
      state_ = State::Disabled;
    } else if (suppressed_) {
      state_ = State::Suppressed;
    } else {
      state_ = stateForHz(hz);
    }
  }

  // Safety latch: revert to baseHz and stay faulted for the rest of the boot.
  constexpr Decision onSwitchFailed(uint64_t nowMs) {
    (void)nowMs;
    ++stats_.switchesFailed;
    faulted_ = true;
    cfg_.enabled = false;
    state_ = State::Faulted;
    if (currentHz_ < cfg_.baseHz) {
      return makeSwitch(cfg_.baseHz, State::Faulted, WakeReason::FaultRevert);
    }
    return {Action::None, currentHz_, State::Faulted, WakeReason::FaultRevert, 0u};
  }

  // Pure evaluation of desired state at `nowMs` (no side effects).
  constexpr Decision decide(uint64_t nowMs) const {
    if (faulted_) {
      if (currentHz_ < cfg_.baseHz) {
        return makeSwitch(cfg_.baseHz, State::Faulted, WakeReason::FaultRevert);
      }
      return {Action::None, currentHz_, State::Faulted, WakeReason::None, 0u};
    }
    if (!cfg_.enabled) {
      if (currentHz_ < cfg_.baseHz) {
        return makeSwitch(cfg_.baseHz, State::Disabled, WakeReason::Disabled);
      }
      return {Action::None, currentHz_, State::Disabled, WakeReason::None, 0u};
    }
    if (suppressed_) {
      if (currentHz_ < cfg_.baseHz) {
        return makeSwitch(cfg_.baseHz, State::Suppressed, WakeReason::Suppressed);
      }
      return {Action::None, currentHz_, State::Suppressed, WakeReason::None, 0u};
    }
    if (powerMode_ == PowerMode::High && cfg_.hold120InHighPower) {
      if (currentHz_ < cfg_.baseHz) {
        return makeSwitch(cfg_.baseHz, State::Active120, WakeReason::PowerMode);
      }
      return {Action::None, currentHz_, State::Active120, WakeReason::None, 0u};
    }

    const uint64_t baseActivity = nowMs >= lastActivityMs_ ? lastActivityMs_ : nowMs;
    const uint64_t baseSwitch = nowMs >= lastSwitchMs_ ? lastSwitchMs_ : nowMs;
    const uint64_t dwellEnd = satAdd(baseSwitch, cfg_.dwellMs);
    const uint32_t t60 = effectiveIdleTo60Ms();
    const uint32_t t30 = effectiveIdleTo30Ms(t60);
    const bool can60 = isSupported(cfg_.idleHz) && cfg_.idleHz < cfg_.baseHz;
    const bool can30 = canUse30Hz();

    if (currentHz_ == cfg_.baseHz) {
      if (!can60) {
        return {Action::None, cfg_.baseHz, State::Active120, WakeReason::None, 0u};
      }
      const uint64_t drop60At = maxU64(satAdd(baseActivity, t60), dwellEnd);
      if (nowMs >= drop60At) {
        return makeSwitch(cfg_.idleHz, State::Idle60, WakeReason::None);
      }
      return {Action::None, cfg_.baseHz, State::Active120, WakeReason::None, drop60At};
    }

    if (currentHz_ == cfg_.idleHz) {
      if (!can60) {
        return makeSwitch(cfg_.baseHz, State::Active120, WakeReason::Disabled);
      }
      if (!can30) {
        return {Action::None, cfg_.idleHz, State::Idle60, WakeReason::None, 0u};
      }
      const uint64_t drop30At = maxU64(satAdd(baseActivity, t30), dwellEnd);
      if (nowMs >= drop30At) {
        return makeSwitch(cfg_.deepIdleHz, State::DeepIdle30, WakeReason::None);
      }
      return {Action::None, cfg_.idleHz, State::Idle60, WakeReason::None, drop30At};
    }

    if (currentHz_ == cfg_.deepIdleHz) {
      if (!can30) {
        return makeSwitch(can60 ? cfg_.idleHz : cfg_.baseHz,
                          can60 ? State::Idle60 : State::Active120, WakeReason::Disabled);
      }
      return {Action::None, cfg_.deepIdleHz, State::DeepIdle30, WakeReason::None, 0u};
    }

    // Unknown/higher rate while idle refresh enabled: stay put until next explicit activity.
    return {Action::None, currentHz_, State::Active120, WakeReason::None, 0u};
  }

 private:
  Config cfg_;
  State state_ = State::Disabled;
  PowerMode powerMode_ = PowerMode::Auto;
  uint32_t currentHz_ = 120u;
  uint64_t lastActivityMs_ = 0u;
  uint64_t lastSwitchMs_ = 0u;
  bool suppressed_ = false;
  bool faulted_ = false;
  Stats stats_{};

  constexpr void sanitizeConfig() {
    if (!cfg_.baseHz) cfg_.baseHz = 120u;
    if (!cfg_.idleHz || cfg_.idleHz >= cfg_.baseHz) cfg_.idleHz = 60u;
    if (!cfg_.deepIdleHz || cfg_.deepIdleHz >= cfg_.idleHz) cfg_.deepIdleHz = 30u;
    if (cfg_.idleTo30Ms < cfg_.idleTo60Ms) cfg_.idleTo30Ms = cfg_.idleTo60Ms;
  }

  constexpr bool isSupported(uint32_t hz) const {
    const uint32_t bit = modeBitForHz(hz);
    return bit != 0u && (cfg_.supportedMask & bit) != 0u;
  }

  constexpr bool canUse30Hz() const {
    if (!isSupported(cfg_.deepIdleHz) || cfg_.deepIdleHz >= cfg_.idleHz) return false;
    if (cfg_.allow30Hz) return true;
    return powerMode_ == PowerMode::Low && cfg_.allow30InLowPower;
  }

  constexpr uint32_t effectiveIdleTo60Ms() const {
    if (powerMode_ == PowerMode::Low) {
      const uint32_t halved = cfg_.idleTo60Ms / 2u;
      return halved < 250u ? 250u : halved;
    }
    return cfg_.idleTo60Ms;
  }

  constexpr uint32_t effectiveIdleTo30Ms(uint32_t t60) const {
    uint32_t raw = cfg_.idleTo30Ms;
    if (powerMode_ == PowerMode::Low) {
      const uint32_t halved = raw / 2u;
      raw = halved < 1000u ? 1000u : halved;
    }
    return raw < t60 ? t60 : raw;
  }

  constexpr State stateForHz(uint32_t hz) const {
    if (hz == cfg_.deepIdleHz) return State::DeepIdle30;
    if (hz == cfg_.idleHz) return State::Idle60;
    return State::Active120;
  }

  static constexpr uint64_t maxU64(uint64_t a, uint64_t b) { return a > b ? a : b; }
  static constexpr uint64_t satAdd(uint64_t a, uint64_t b) {
    return (UINT64_MAX - a < b) ? UINT64_MAX : (a + b);
  }

  static constexpr Decision makeSwitch(uint32_t targetHz, State st, WakeReason reason) {
    return {Action::SwitchNow, targetHz, st, reason, 0u};
  }

  constexpr Decision onWakeEvent(uint64_t nowMs, WakeReason reason) {
    if (nowMs >= lastActivityMs_) {
      lastActivityMs_ = nowMs;
    }
    if (faulted_) {
      return currentHz_ < cfg_.baseHz ? makeSwitch(cfg_.baseHz, State::Faulted, WakeReason::FaultRevert)
                                      : Decision{Action::None, currentHz_, State::Faulted, WakeReason::None, 0u};
    }
    if (!cfg_.enabled) {
      return currentHz_ < cfg_.baseHz ? makeSwitch(cfg_.baseHz, State::Disabled, WakeReason::Disabled)
                                      : Decision{Action::None, currentHz_, State::Disabled, WakeReason::None, 0u};
    }
    if (suppressed_) {
      return currentHz_ < cfg_.baseHz ? makeSwitch(cfg_.baseHz, State::Suppressed, WakeReason::Suppressed)
                                      : Decision{Action::None, currentHz_, State::Suppressed, WakeReason::None, 0u};
    }
    if (currentHz_ < cfg_.baseHz) {
      if (!cfg_.instantWakeBypassDwell) {
        const uint64_t baseSwitch = nowMs >= lastSwitchMs_ ? lastSwitchMs_ : nowMs;
        const uint64_t dwellEnd = satAdd(baseSwitch, cfg_.dwellMs);
        if (nowMs < dwellEnd) {
          return {Action::None, currentHz_, stateForHz(currentHz_), WakeReason::None, dwellEnd};
        }
      }
      if (reason == WakeReason::DirtyFrame) ++stats_.wakesFromDirty;
      else if (reason == WakeReason::Input) ++stats_.wakesFromInput;
      else if (reason == WakeReason::Cursor) ++stats_.wakesFromCursor;
      return makeSwitch(cfg_.baseHz, State::Active120, reason);
    }
    return decide(nowMs);
  }
};

// Runtime sysctl machdep.piano_dpu_idle_refresh modes:
//   0 = off (default, zero VFP writes; reverts to 120 Hz if previously lowered)
//   1 = seamless VFP 120 <-> 60 Hz
//   2 = seamless VFP 120 <-> 60 <-> 30 Hz
constexpr uint32_t kSysctlOff = 0u;
constexpr uint32_t kSysctl60 = 1u;
constexpr uint32_t kSysctl30 = 2u;

constexpr bool parseSysctlMode(int value, uint32_t *out) {
  if (value < 0 || value > 2) return false;
  if (out) *out = static_cast<uint32_t>(value);
  return true;
}

// Apply runtime sysctl mode while respecting native-gop-display-vrr-min-hz (0 = unrestricted live A/B)
// and the piano-dpu-dyn-idle interlock when dynamic refresh is active.
// Prevents conflicting VFP writes below the floor advertised to WindowServer via IOMFBDisplayRefresh
// or fighting against runtime dynamic refresh transitions unless piano-dpu-dyn-idle=1 opts in.
constexpr Decision applySysctlMode(StateMachine &sm, uint32_t mode, uint32_t vrrMinHz,
                                   bool isHfp144, uint64_t nowMs,
                                   bool dynRefreshActive = false, bool dynIdleAllowed = false) {
  if (mode == kSysctlOff || isHfp144 || (dynRefreshActive && !dynIdleAllowed)) {
    return sm.setEnabled(false, nowMs);
  }
  Config cfg = sm.config();
  const bool allow60 = (vrrMinHz == 0u || vrrMinHz <= cfg.idleHz);
  const bool allow30 = (mode >= kSysctl30) && (vrrMinHz == 0u || vrrMinHz <= cfg.deepIdleHz);
  cfg.allow30Hz = allow30;
  cfg.supportedMask = cfg.baseHz ? modeBitForHz(cfg.baseHz) : kMode120;
  if (allow60) cfg.supportedMask |= modeBitForHz(cfg.idleHz);
  if (allow30) cfg.supportedMask |= modeBitForHz(cfg.deepIdleHz);
  sm.updateConfig(cfg);
  return sm.setEnabled(allow60, nowMs);
}

}  // namespace idlerefresh
}  // namespace pianodpu
