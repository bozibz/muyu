// SPDX-License-Identifier: BSD-2-Clause-Patent
// One owner of VFP changes. All methods are called with the slices lock held.
// The worker drops that lock across blocking panel operations, including rollback.
#pragma once
#include "DpuIdleRefresh.h"

namespace pianodpu {
namespace idlerefresh {

struct Limits {
  uint32_t floorHz;
  bool dynamic;
  bool dynamicIdle;
  bool fixed;
  uint32_t idleMs;
  uint32_t dwellMs;
  bool sameGroup30 = false;
  bool legacyAuto = false;
};

class Worker {
 public:
  void start(Limits limits, uint32_t mode, uint32_t actualHz, uint64_t now)
  {
    limits_ = limits;
    lastUs_ = 0;
    lastWake_ = WakeReason::None;
    dropping_ = false;
    generation_ = 0;
    Config config;
    config.idleTo60Ms = limits.idleMs;
    config.dwellMs = limits.dwellMs;
    sm_ = StateMachine(config);
    sm_.reset(now);
    mode_ = mode;
    pending_ = WakeReason::None;
    if (limits.legacyAuto && actualHz == config.idleHz) {
      pinned_ = false;
      legacy(actualHz, now);
      configure(mode, now);
    } else {
      manual(actualHz, now);
    }
  }

  // A manually selected lower rate must never be mistaken for an idle drop, even
  // if it happens to be the same rate that we just programmed.
  void manual(uint32_t actualHz, uint64_t now)
  {
    boundary(now);
    pinned_ = actualHz != sm_.config().baseHz;
    lowered_ = false;
    pending_ = WakeReason::None;
    sm_.observe(actualHz, now);
    configure(mode_, now);
  }

  // Keep the observed rate in sync when ownership changes from legacy auto.
  void legacy(uint32_t actualHz, uint64_t now)
  {
    boundary(now);
    sm_.observe(actualHz, now);
    lowered_ = mode_ && !pinned_ && actualHz < sm_.config().baseHz;
  }

  void show(uint32_t actualHz, uint64_t now)
  {
    boundary(now);
    if (actualHz == sm_.config().baseHz) lowered_ = false;
    if (!lowered_ && actualHz != sm_.config().baseHz) pinned_ = true;
    pending_ = lowered_ ? WakeReason::DirtyFrame : WakeReason::None;
    sm_.observe(actualHz, now);
    configure(mode_, now);  // Same VRR floor and dynamic interlock as boot and sysctl.
  }

  void configure(uint32_t mode, uint64_t now)
  {
    if (mode != mode_) boundary(now);
    if (mode && !mode_ && !pinned_ && sm_.currentHz() < sm_.config().baseHz) lowered_ = true;
    mode_ = mode;
    // Generic policy can request 30, but an O81 30 Hz mode also needs a
    // panel rate-group change. The idle worker only owns VFP writes.
    const uint32_t effective = mode == kSysctl30 && !limits_.sameGroup30 ? kSysctl60 : mode;
    (void)applySysctlMode(sm_, effective, limits_.floorHz, pinned_ || limits_.fixed, now,
                          limits_.dynamic, limits_.dynamicIdle);
    // Off followed immediately by On must not lose the restore already requested.
    if ((lowered_ || dropping_) && !sm_.config().enabled) pending_ = WakeReason::Disabled;
  }

  // Return true only when the sleeping worker needs to be kicked. Input during a
  // drop still sees 120 Hz in sm_: remember it until the hardware reports back.
  bool event(WakeReason reason, uint64_t now)
  {
    if (!sm_.config().enabled || sm_.faulted()) return false;
    if (reason == WakeReason::Input) (void)sm_.onInputEvent(now);
    else if (reason == WakeReason::Cursor) (void)sm_.onCursorMove(now);
    else (void)sm_.onDirtyFrame(now);
    if ((!lowered_ && !dropping_) || pending_ != WakeReason::None) return false;
    pending_ = reason;
    return true;
  }

  Decision decide(uint64_t now) const
  {
    if (pinned_ || sm_.faulted() || (!lowered_ && !sm_.config().enabled)) return {};
    if (lowered_ && pending_ != WakeReason::None)
      return {Action::SwitchNow, sm_.config().baseHz, State::Active120, pending_, 0};
    return sm_.decide(now);
  }

  Decision begin(uint64_t now)
  {
    const Decision d = decide(now);  // Recheck after panel, colour and counter work.
    dropping_ = d.action == Action::SwitchNow && d.targetHz < sm_.currentHz();
    return d;
  }

  void applied(uint32_t actualHz, uint64_t now, uint32_t elapsedUs)
  {
    idleMs_ = residency(now);
    changedMs_ = now;
    dropping_ = false;
    lowered_ = actualHz < sm_.config().baseHz;
    if (!lowered_) {
      lastWake_ = pending_;
      pending_ = WakeReason::None;
    }
    lastUs_ = elapsedUs;
    sm_.onSwitchApplied(actualHz, now);
  }

  void failed(uint64_t now)
  {
    boundary(now);
    dropping_ = lowered_ = false;
    pending_ = WakeReason::None;
    (void)sm_.onSwitchFailed(now);
  }

  // Meaningful only within a generation; a manual change, mode change
  // or panel wake invalidates a measurement without arming another timer.
  uint64_t residency(uint64_t now) const
  {
    return idleMs_ + (lowered_ && sm_.currentHz() == 60u && now >= changedMs_ ? now - changedMs_ : 0u);
  }
  uint32_t generation() const { return generation_; }
  uint32_t currentHz() const { return sm_.currentHz(); }
  uint32_t mode() const { return mode_; }
  bool enabled() const { return sm_.config().enabled; }
  bool ownsDrop() const { return lowered_ && !pinned_ && !sm_.faulted() && sm_.currentHz() == 60u; }
  bool ownsTiming() const { return mode_ || lowered_ || dropping_; }
  bool pinned() const { return pinned_; }
  const Stats &stats() const { return sm_.stats(); }
  WakeReason lastWake() const { return lastWake_; }
  uint32_t lastUs() const { return lastUs_; }

 private:
  void boundary(uint64_t now)
  {
    ++generation_;
    idleMs_ = 0;
    changedMs_ = now;
  }

  StateMachine sm_;
  uint64_t changedMs_ = 0, idleMs_ = 0;
  uint32_t generation_ = 0;
  Limits limits_{};
  uint32_t mode_ = 0;
  bool pinned_ = true;
  bool lowered_ = false;
  bool dropping_ = false;
  WakeReason pending_ = WakeReason::None;
  WakeReason lastWake_ = WakeReason::None;
  uint32_t lastUs_ = 0;
};

}  // namespace idlerefresh
}  // namespace pianodpu
