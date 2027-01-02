// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <cstdint>

// STATUS (audited 2026-12-22): OFFLINE-ONLY / NOT WIRED INTO RUNTIME (`PianoWifi.cpp`).
// Retained strictly for unit-tested protocol contract and ROC backoff modeling (`tests/awdl_host.cpp`,
// `tests/perf_aspm_host.cpp`). It deliberately registers no OS interface and sends no firmware commands.
namespace awdl_contract {

enum class Lifecycle : uint8_t { Empty, Created, Configured, Running, Stopping, Removed };
enum class Role : uint8_t { None, Master, Client };
enum class RoleState : uint8_t { Idle, Requested, Granted, Active };
enum class Result : uint8_t {
  Ok, BadState, BadRole, RolePending, NotAssociated, Busy, QueueFull,
  RateLimited, BluetoothPriority, Unsupported
};
enum class FrameClass : uint8_t { PublicAction, VendorAction, OtherAction };
enum class LengthBucket : uint8_t { UpTo64, UpTo128, UpTo256, Over256 };

struct Counters {
  uint32_t create = 0, configure = 0, start = 0, stop = 0, remove = 0;
  uint32_t roleRequested = 0, roleGranted = 0, roleRejected = 0, roleActivated = 0;
  uint32_t queued = 0, sent = 0, queueFull = 0, rateLimited = 0;
  uint32_t btBusy = 0, btDeferred = 0, droppedOnStop = 0;
};

struct FrameMeta {
  FrameClass kind = FrameClass::OtherAction;
  LengthBucket length = LengthBucket::UpTo64;
};

class Contract {
 public:
  static constexpr uint8_t kQueueCapacity = 4;
  static constexpr uint8_t kTokenCapacity = 4;
  static constexpr uint64_t kTokenPeriodMs = 100;

  Result create() {
    if (life_ != Lifecycle::Empty && life_ != Lifecycle::Removed) return Result::BadState;
    clearTransient(); life_ = Lifecycle::Created; ++count_.create; return Result::Ok;
  }
  Result configure() {
    if (life_ != Lifecycle::Created) return Result::BadState;
    life_ = Lifecycle::Configured; ++count_.configure; return Result::Ok;
  }
  Result start() {
    if (life_ != Lifecycle::Configured) return Result::BadState;
    life_ = Lifecycle::Running; ++count_.start; return Result::Ok;
  }
  Result requestRole(Role role) {
    if (life_ != Lifecycle::Running || roleState_ != RoleState::Idle) return Result::BadState;
    if (role != Role::Master && role != Role::Client) return Result::BadRole;
    requestedRole_ = role; roleState_ = RoleState::Requested; ++count_.roleRequested;
    return Result::Ok;
  }
  Result roleGranted(bool accepted) {
    if (roleState_ != RoleState::Requested) return Result::BadState;
    if (!accepted) { roleState_ = RoleState::Idle; requestedRole_ = Role::None; ++count_.roleRejected; return Result::Unsupported; }
    roleState_ = RoleState::Granted; ++count_.roleGranted; return Result::Ok;
  }
  Result activateRole(bool infrastructureAssociated) {
    if (roleState_ != RoleState::Granted) return Result::BadState;
    if (!infrastructureAssociated) return Result::NotAssociated;
    roleState_ = RoleState::Active; ++count_.roleActivated; return Result::Ok;
  }
  Result roleTimeout() {
    if (roleState_ != RoleState::Requested && roleState_ != RoleState::Granted) return Result::BadState;
    roleState_ = RoleState::Idle; requestedRole_ = Role::None; return Result::Unsupported;
  }
  void setInfrastructureState(bool associated, bool scanning, bool recovering) {
    associated_ = associated; scanning_ = scanning; recovering_ = recovering;
  }
  void setBluetoothHighPriority(bool busy) { bluetoothBusy_ = busy; if (busy) ++count_.btBusy; }
  Result enqueue(FrameMeta meta, uint64_t nowMs) {
    if (life_ != Lifecycle::Running || roleState_ != RoleState::Active) return Result::BadState;
    if (!associated_) return Result::NotAssociated;
    if (scanning_ || recovering_) return Result::Busy;
    refill(nowMs);
    if (bluetoothBusy_) { ++count_.btDeferred; return Result::BluetoothPriority; }
    if (tokens_ == 0) { ++count_.rateLimited; return Result::RateLimited; }
    if (queueSize_ == kQueueCapacity) { ++count_.queueFull; return Result::QueueFull; }
    --tokens_; queue_[tail_] = meta; tail_ = (tail_ + 1) % kQueueCapacity; ++queueSize_; ++count_.queued;
    return Result::Ok;
  }
  Result dequeue(FrameMeta *out) {
    if (!out || queueSize_ == 0) return Result::BadState;
    if (bluetoothBusy_) { ++count_.btDeferred; return Result::BluetoothPriority; }
    *out = queue_[head_]; head_ = (head_ + 1) % kQueueCapacity; --queueSize_; ++count_.sent;
    return Result::Ok;
  }
  Result stop() {
    if (life_ != Lifecycle::Running && life_ != Lifecycle::Configured) return Result::BadState;
    life_ = Lifecycle::Stopping; count_.droppedOnStop += queueSize_; queueSize_ = head_ = tail_ = 0;
    roleState_ = RoleState::Idle; requestedRole_ = Role::None; bluetoothBusy_ = false;
    life_ = Lifecycle::Configured; ++count_.stop; return Result::Ok;
  }
  Result remove() {
    if (life_ == Lifecycle::Running || life_ == Lifecycle::Stopping) return Result::BadState;
    if (life_ != Lifecycle::Configured && life_ != Lifecycle::Created) return Result::BadState;
    clearTransient(); life_ = Lifecycle::Removed; ++count_.remove; return Result::Ok;
  }
  Lifecycle lifecycle() const { return life_; }
  RoleState roleState() const { return roleState_; }
  Role requestedRole() const { return requestedRole_; }
  uint8_t queued() const { return queueSize_; }
  const Counters &counters() const { return count_; }

 private:
  void refill(uint64_t nowMs) {
    if (!clockStarted_) { clockStarted_ = true; lastRefillMs_ = nowMs; return; }
    if (nowMs < lastRefillMs_) return;
    uint64_t periods = (nowMs - lastRefillMs_) / kTokenPeriodMs;
    if (!periods) return;
    uint64_t updated = tokens_ + periods;
    tokens_ = updated > kTokenCapacity ? kTokenCapacity : static_cast<uint8_t>(updated);
    lastRefillMs_ += periods * kTokenPeriodMs;
  }
  void clearTransient() {
    roleState_ = RoleState::Idle; requestedRole_ = Role::None; queueSize_ = head_ = tail_ = 0;
    associated_ = scanning_ = recovering_ = bluetoothBusy_ = false;
    clockStarted_ = false; tokens_ = kTokenCapacity; lastRefillMs_ = 0;
  }
  Lifecycle life_ = Lifecycle::Empty;
  RoleState roleState_ = RoleState::Idle;
  Role requestedRole_ = Role::None;
  bool associated_ = false, scanning_ = false, recovering_ = false, bluetoothBusy_ = false;
  bool clockStarted_ = false;
  uint8_t tokens_ = kTokenCapacity, head_ = 0, tail_ = 0, queueSize_ = 0;
  uint64_t lastRefillMs_ = 0;
  FrameMeta queue_[kQueueCapacity]{};
  Counters count_{};
};

// Clean-room AWDL social-channel and STA off-channel ROC backoff scaffolding
// (inspired conceptually by UniXNU/Ath12kWifi PR #23/#26; strictly opt-in behind piano-wifi-awdl=1,
// default 0; does not register OS interfaces or alter normal station operation).
struct SocialChannel {
  uint8_t channel;
  uint16_t freqMhz;
};

inline constexpr SocialChannel kSocialChannels[] = {
  {6u, 2437u},
  {44u, 5220u},
  {149u, 5745u},
};
inline constexpr uint8_t kSocialChannelCount = sizeof(kSocialChannels) / sizeof(kSocialChannels[0]);
inline constexpr uint16_t kAvailabilityWindowTu = 16u;
inline constexpr uint8_t kSlotsPerPeriod = 16u;

inline bool isSocialChannelFreq(uint32_t freqMhz)
{
  for (uint8_t i = 0; i < kSocialChannelCount; ++i)
    if (kSocialChannels[i].freqMhz == freqMhz) return true;
  return false;
}

// STA coexistence state and PR #26 off-channel ROC gap gating (clean-room BSD-2-Clause-Patent):
// under sustained bulk, high-throughput, or interactive STA activity (without discoveryBoost),
// only genuine queued AWDL data TX (hasTxData == true) switches to the balanced transfer gap;
// idle action frames, pending control frames, and peer escalation keep home-channel airtime.
struct StaCoexState {
  bool connected = false;
  uint32_t homeFreqMhz = 0;
  bool staActive = false;
  bool highThroughput = false;
  bool bulkThroughput = false;
};

inline constexpr uint32_t kStaBulkRocGapMs = 2000u;     // >99.1% home airtime during bulk downloads
inline constexpr uint32_t kStaStreamRocGapMs = 1000u;   // >95% home airtime during streaming / discovery boost
inline constexpr uint32_t kStaQuietRocGapMs = 400u;     // protects interactive STA (ping/SSH/DNS/web)
inline constexpr uint32_t kStaStreamXferGapMs = 96u;    // balanced gap when real AWDL data TX is queued
inline constexpr uint32_t kStaEscalatedGapMs = 32u;
inline constexpr uint32_t kStaRocMinGapMs = 56u;
inline constexpr uint32_t kStaIdleRocGapMs = 150u;

inline uint32_t awdlOffchanRocGapMs(const StaCoexState &coex, uint32_t targetFreqMhz, bool escalated,
                                    uint8_t peerCount, bool hasPendingTx, bool hasTxData,
                                    bool discoveryBoost)
{
  if (!coex.connected || coex.homeFreqMhz == 0u || targetFreqMhz == 0u ||
      targetFreqMhz == coex.homeFreqMhz)
    return 0u;
  if (coex.bulkThroughput) {
    if (hasTxData) return kStaStreamXferGapMs;
    return discoveryBoost ? kStaStreamRocGapMs : kStaBulkRocGapMs;
  }
  if (coex.highThroughput) {
    return hasTxData ? kStaStreamXferGapMs : kStaStreamRocGapMs;
  }
  if (coex.staActive && !discoveryBoost) {
    return hasTxData ? kStaStreamXferGapMs : kStaQuietRocGapMs;
  }
  if (escalated) return kStaEscalatedGapMs;
  if (hasPendingTx) return kStaRocMinGapMs;
  return peerCount > 0u ? kStaRocMinGapMs : kStaIdleRocGapMs;
}

inline bool awdlShouldSwitchOffchan(const StaCoexState &coex, uint32_t targetFreqMhz, bool hasTxData,
                                    bool discoveryBoost)
{
  if (!coex.connected || coex.homeFreqMhz == 0u || targetFreqMhz == 0u ||
      targetFreqMhz == coex.homeFreqMhz)
    return false;
  const bool staBusy = coex.staActive || coex.highThroughput || coex.bulkThroughput;
  if (!staBusy) return true;
  if (hasTxData) return true;
  return discoveryBoost && !coex.bulkThroughput;
}

struct RocBackoffState {
  static constexpr uint32_t kBaseBackoffMs = 100u;
  static constexpr uint32_t kMaxBackoffMs = 1600u;
  static constexpr uint8_t kIdleEscalationLimit = 3u;

  uint32_t backoffMs = kBaseBackoffMs;
  uint64_t nextAllowedMs = 0;
  uint8_t idleActionStreak = 0;
  uint32_t deferredCount = 0;
  uint32_t grantedCount = 0;

  void reset()
  {
    backoffMs = kBaseBackoffMs;
    nextAllowedMs = 0;
    idleActionStreak = 0;
  }

  // Returns true if an AWDL off-channel ROC slot may run now while protecting an active STA link.
  // Idle action frames escalate the backoff window (capped at kMaxBackoffMs) so STA stays on its
  // home channel; genuine peer data traffic resets the backoff back to baseline.
  bool allowRoc(bool awdlOptIn, bool staAssociated, bool isIdleAction, uint64_t nowMs)
  {
    if (!awdlOptIn) {
      ++deferredCount;
      return false;
    }
    if (!staAssociated) {
      reset();
      ++grantedCount;
      return true;
    }
    if (nowMs < nextAllowedMs) {
      ++deferredCount;
      return false;
    }
    if (isIdleAction) {
      if (idleActionStreak < kIdleEscalationLimit) ++idleActionStreak;
      if (idleActionStreak >= kIdleEscalationLimit) {
        const uint32_t doubled = backoffMs > kMaxBackoffMs / 2u ? kMaxBackoffMs : backoffMs * 2u;
        backoffMs = doubled;
      }
      nextAllowedMs = nowMs + backoffMs;
      ++deferredCount;
      return false;
    }
    reset();
    nextAllowedMs = nowMs + kBaseBackoffMs;
    ++grantedCount;
    return true;
  }

  // PR #26 coexistence gate: when STA is busy (active, high-throughput, or bulk), switch channel
  // only when real AWDL data TX is queued (`hasTxData == true`). Idle action frames, escalated
  // control traffic, and pending non-data frames never preempt STA home-channel airtime.
  bool allowRocCoex(bool awdlOptIn, const StaCoexState &coex, uint32_t targetFreqMhz,
                    bool escalated, uint8_t peerCount, bool hasPendingTx, bool hasTxData,
                    bool discoveryBoost, uint64_t nowMs)
  {
    if (!awdlOptIn) {
      ++deferredCount;
      return false;
    }
    const bool offchan = coex.connected && coex.homeFreqMhz != 0u &&
                         targetFreqMhz != 0u && targetFreqMhz != coex.homeFreqMhz;
    if (!offchan) {
      reset();
      ++grantedCount;
      return true;
    }
    const uint32_t gapMs = awdlOffchanRocGapMs(coex, targetFreqMhz, escalated, peerCount,
                                               hasPendingTx, hasTxData, discoveryBoost);
    const bool staBusy = coex.staActive || coex.highThroughput || coex.bulkThroughput;
    if (staBusy && !hasTxData) {
      if (idleActionStreak < kIdleEscalationLimit) ++idleActionStreak;
      nextAllowedMs = nowMs + gapMs;
      ++deferredCount;
      return false;
    }
    if (nowMs < nextAllowedMs) {
      ++deferredCount;
      return false;
    }
    reset();
    nextAllowedMs = nowMs + gapMs;
    ++grantedCount;
    return true;
  }
};

}  // namespace awdl_contract
