// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Leo Zhang.
// User intent shared by the Apple80211 request threads and the radio's one
// worker. A stop survives a quick off/on or disconnect/join until the worker
// finishes the old station's teardown. Only the worker acknowledges stops.
#pragma once
#include <stdint.h>

namespace pianowifi {
// Serialized with the profile store. Native control is sticky across radio
// restarts, while every accepted SET20 grants exactly one station attempt.
struct WifiJoinRequest {
  static constexpr uint64_t kTimeoutMs = 9500; // handshake after the worker takes the profile
  static constexpr uint64_t kAcceptTimeoutMs = 22000; // cold radio startup and scan
  bool nativeOwner = false;
  uint32_t generation = 0;
  uint32_t radioRestart = 0;
  uint64_t deadline = 0;
  bool consumed = false;
  uint32_t terminal = 2;

  void accept(uint32_t gen, uint64_t now, uint32_t restart) {
    nativeOwner = true;
    generation = gen;
    radioRestart = restart;
    deadline = now + kAcceptTimeoutMs;
    consumed = false;
    terminal = 0;
  }
  void cancel() { nativeOwner = true; terminal = 2; }
  // The same request again on the pass that runs it (a wake's restart, a rejoin after the access point
  // ended the association): its receipt belongs to that pass.
  void rearm(uint64_t now, uint32_t restart, uint64_t extraWaitMs = 0) {
    if (!nativeOwner || !generation) return;
    radioRestart = restart;
    const uint64_t maxU64 = ~uint64_t(0);
    const uint64_t withExtra = extraWaitMs > maxU64 - now ? maxU64 : (now + extraWaitMs);
    deadline = kAcceptTimeoutMs > maxU64 - withExtra ? maxU64 : (withExtra + kAcceptTimeoutMs);
    consumed = false;
    terminal = 0;
  }
  uint32_t result(uint64_t now) const { return !terminal && now >= deadline ? 9u : terminal; }
  bool canStart(uint64_t now) const { return !nativeOwner || (!consumed && !result(now)); }
  void consume(uint64_t now) {
    if (nativeOwner) { consumed = true; deadline = now + kTimeoutMs; }
  }
  bool finish(uint32_t gen, uint32_t status, uint64_t now, uint32_t restart) {
    if (!gen || gen != generation || terminal) return false;
    terminal = (status == 1u) ? 1u : (now >= deadline ? 9u : status);
    // A request queued during a restart belongs to the new pass once it authorizes there.
    if (terminal == 1) radioRestart = restart;
    return terminal != 0;
  }
  uint32_t currentReceipt(uint64_t now, uint32_t restart, uint32_t stationGeneration,
                          bool stationActive, bool stationAuthorized) const {
    if (!nativeOwner || radioRestart != restart) return 0;
    const uint32_t status = result(now);
    const bool sameStation = consumed && stationGeneration == generation;
    if (status == 0 && (!consumed || (sameStation && stationActive))) return generation;
    if (status == 1 && sameStation && stationAuthorized) return generation;
    return 0;
  }
};

struct WifiUserControl;
// SET19 and SET20 carry no user-origin bit. Keep boot safety until a root-
// controlled arm explicitly enables physical OFF. Neither startup ON nor
// automatic joins can establish that the user requested a power change.
struct WifiBootPower {
  uint32_t armed = 0;
  bool enabled = true; // configured once, before publishing the driver
  void arm() { __atomic_store_n(&armed, 1u, __ATOMIC_RELEASE); }
  bool isArmed() const { return __atomic_load_n(&armed, __ATOMIC_ACQUIRE) != 0; }
  bool suppressOff() const { return enabled && !isArmed(); }
  bool setPower(WifiUserControl &owner, bool on) const;
};

struct WifiUserControl {
  enum : uint32_t { kPower = 1, kJoin = 2, kCycle = 4, kSerial = 8 };
  uint32_t word = kPower | kJoin;
  uint32_t applied = 0;

  uint32_t read() const { return __atomic_load_n(&word, __ATOMIC_ACQUIRE); }
  static bool power(uint32_t w) { return (w & kPower) != 0; }
  // GET19 stays ON until the worker confirms physical OFF.
  static bool reportedPower(uint32_t w) { return (w & (kPower | kCycle)) != 0; }
  static uint32_t serial(uint32_t w) { return w >> 3; }
  static bool joinRequested(uint32_t w) { return (w & (kPower | kJoin | kCycle)) == (kPower | kJoin); }
  bool pending(uint32_t w) const { return serial(w) != __atomic_load_n(&applied, __ATOMIC_ACQUIRE); }
  bool allowed(uint32_t w) const { return joinRequested(w) && !pending(w); }
  static bool radioStop(uint32_t w) { return !power(w) || (w & kCycle); }
  bool radioStop() const { return radioStop(read()); }
  static bool canReportJoinReceipt(uint32_t w, bool radioUsable, bool stopRequested) {
    return joinRequested(w) && radioUsable && !stopRequested;
  }
  bool radioOffConfirmed(uint32_t request) const {
    const uint32_t current = read();
    return serial(current) == serial(request) && !(current & kCycle) && !pending(request);
  }

  uint32_t setPower(bool on) {
    uint32_t old = read(), next;
    do {
      // ON can reopen the station gate after a sleep-preparation SET22.
      // Native callers still need a fresh association request.
      if (power(old) == on && (!on || (old & kJoin))) return old;
      next = on ? (old | kPower | kJoin) : ((old + kSerial) & ~(kPower | kJoin)) | kCycle;
    } while (!__atomic_compare_exchange_n(&word, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return next;
  }
  uint32_t disconnect() {
    uint32_t old = read(), next;
    do {
      if (!(old & kJoin)) return old;
      // A pending physical cycle already tears down the station. Keep its
      // serial so a sleep-preparation leave cannot invalidate its OFF ack.
      next = ((old & kCycle) ? old : old + kSerial) & ~kJoin;
    } while (!__atomic_compare_exchange_n(&word, &old, next, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return next;
  }
  uint32_t leave() { return disconnect(); }
  bool join() {
    uint32_t old = read();
    do {
      if (!power(old)) return false;
    } while (!__atomic_compare_exchange_n(&word, &old, old | kJoin, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    return true;
  }
  void stopped(uint32_t w) { __atomic_store_n(&applied, serial(w), __ATOMIC_RELEASE); }
  // Called after WLAN_EN is low and DMA is disabled. A concurrent new off
  // remains pending. ON can change the flags of the same cycle.
  void radioOff(uint32_t w) {
    uint32_t current = read();
    do {
      if (serial(current) != serial(w)) return;
    } while (!__atomic_compare_exchange_n(&word, &current, current & ~kCycle, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    stopped(w);
  }
};
inline bool WifiBootPower::setPower(WifiUserControl &owner, bool on) const
{
  if (!on && suppressOff()) return false;
  owner.setPower(on);
  return true;
}

// Race-free generation-counter wait gate for parked/disabled radio worker threads.
// Sample epoch() before inspecting lifecycle state; wait() skips sleeping if a
// concurrent writer signaled after that sample (zero lost wakeups, zero polling).
struct WifiParkGate {
  uint32_t gen = 0;

  uint32_t epoch() const { return __atomic_load_n(&gen, __ATOMIC_ACQUIRE); }

  template <class Ops>
  void signal(Ops &ops) {
    ops.lock();
    __atomic_add_fetch(&gen, 1u, __ATOMIC_RELEASE);
    ops.wakeAll();
    ops.unlock();
  }

  template <class Ops>
  bool wait(Ops &ops, uint32_t seenEpoch, bool hasDeadline, uint64_t waitMs) {
    ops.lock();
    bool slept = false;
    if (__atomic_load_n(&gen, __ATOMIC_ACQUIRE) == seenEpoch) {
      slept = true;
      if (hasDeadline) ops.sleepMs(waitMs);
      else ops.sleepForever();
    }
    ops.unlock();
    return slept;
  }
};

// Bounded retry interval while WifiUserControl::kCycle remains pending (e.g.
// transient wifiOffPins() readback failure before radioOff() confirms).
constexpr uint32_t kOffPinRetryMs = 20;

enum class ParkWaitMode : uint8_t {
  Stop = 0,
  ContinueNow,
  IdleForever,
  OffPinRetry,
  BackoffTimed,
};

struct ParkWaitPlan {
  ParkWaitMode mode = ParkWaitMode::IdleForever;
  uint64_t waitMs = 0;
};

// Pure wait decision for restartWait(): zero periodic wakeups when Wi-Fi is
// disabled or parked for system sleep/idle; bounded retry only while kCycle
// awaits physical pin confirmation; single timed sleep for failure backoff.
inline ParkWaitPlan planParkWait(bool radioStopped, bool userParked, bool kCyclePending,
                                 bool sysSleepParked, bool untilWake,
                                 uint64_t nowMs, uint64_t untilMs)
{
  if (radioStopped) return {ParkWaitMode::Stop, 0};
  if (userParked) {
    if (kCyclePending) return {ParkWaitMode::OffPinRetry, kOffPinRetryMs};
    return {ParkWaitMode::IdleForever, 0};
  }
  if (sysSleepParked || untilWake) return {ParkWaitMode::IdleForever, 0};
  if (nowMs >= untilMs) return {ParkWaitMode::ContinueNow, 0};
  return {ParkWaitMode::BackoffTimed, untilMs - nowMs};
}

enum class ParkAckMode : uint8_t {
  Done = 0,
  WaitTimed,
  TimedOut,
};

struct ParkAckPlan {
  ParkAckMode mode = ParkAckMode::Done;
  uint64_t waitMs = 0;
};

// Pure wait decision for event-driven park/stop/radio-off acknowledgement
// waits (piano-wifi-park-event=1 default; =0 restores legacy IOSleep(10) polling): avoids IOSleep(10) polling by
// waiting once on IOLockSleepDeadline for the remaining bounded interval.
inline ParkAckPlan planParkAckWait(bool conditionMet, uint64_t nowMs, uint64_t deadlineMs)
{
  if (conditionMet) return {ParkAckMode::Done, 0};
  if (nowMs >= deadlineMs) return {ParkAckMode::TimedOut, 0};
  return {ParkAckMode::WaitTimed, deadlineMs - nowMs};
}

enum class ParkAckStop : uint8_t {
  None = 0,
  Confirmed,
  WokeEarly,
  RadioStopped,
  LadderInactive,
  TimedOut,
};

struct ParkAckOutcome {
  ParkAckMode mode = ParkAckMode::Done;
  ParkAckStop stop = ParkAckStop::None;
  uint64_t waitMs = 0;
};

// Unified, race-safe decision table for parkRadio() and PIANO_WIFI_USER_OFF ack waits
// (shared by both event-driven park-event=1 and legacy IOSleep(10) modes): always exits
// immediately on confirmation, unified wokeEarly, gRadioStopped, or !gLadderActive.
inline ParkAckOutcome planParkAckRace(bool confirmed, bool wokeEarly, bool radioStopped,
                                      bool ladderActive, uint64_t nowMs, uint64_t deadlineMs)
{
  if (confirmed) return {ParkAckMode::Done, ParkAckStop::Confirmed, 0};
  if (wokeEarly) return {ParkAckMode::Done, ParkAckStop::WokeEarly, 0};
  if (radioStopped) return {ParkAckMode::Done, ParkAckStop::RadioStopped, 0};
  if (!ladderActive) return {ParkAckMode::Done, ParkAckStop::LadderInactive, 0};
  if (nowMs >= deadlineMs) return {ParkAckMode::TimedOut, ParkAckStop::TimedOut, 0};
  return {ParkAckMode::WaitTimed, ParkAckStop::None, deadlineMs - nowMs};
}
}
