// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portable auto-connect / rejoin retry policy for PianoWifi level 7/8.
// Extracted and hardened after investigating intermittent boot auto-connect failures
//.
//
// Fixes:
// 1. Classifies errors as transient vs permanent/credential so permanent failures
//    (missing profile, security mismatch, auth refusal, message build failure, user stop)
//    stop immediately instead of retrying blindly and locking out APs.
// 2. Requests a fresh scan (scanFirst) even when the FIRST join fails before association
//    (stale scan list, no answer, timeout), not only after a subsequent disconnect.
// 3. Extends native SET20 transient retry budget from 3 (17 s) to 5 (67 s) with bounded
//    backoff and adds the sleep window to rearm() deadlines so backoff never eats into
//    the cold-scan + auth + assoc + handshake budget.
//
// Pure C++ types only (no OS headers, no allocation, no locks, no sensitive data).
#pragma once
#include <stdint.h>
#include "WifiSta.h"

namespace pianowifi {

inline constexpr uint32_t kRetryNativeMaxAttempts = 5u;
inline constexpr uint32_t kRetryBackoffTableMs[] = {
    2000u, 5000u, 10000u, 20000u, 30000u, 60000u, 60000u, 120000u, 300000u,
};
inline constexpr uint32_t kRetryBackoffSteps =
    uint32_t(sizeof(kRetryBackoffTableMs) / sizeof(kRetryBackoffTableMs[0]));

enum class RetryClass : uint8_t {
  Permanent = 0,  // do not retry automatically (credential/security/policy/stop)
  Transient = 1,  // eligible for bounded backoff retry
};

inline RetryClass retryClassifyError(int staError, uint32_t disconnect)
{
  // An explicit disconnect event from firmware/AP after start is eligible for rejoin
  // unless overridden by a permanent error code below.
  switch (staError) {
  case kStaErrNoProfile:
  case kStaErrSecurity:
  case kStaErrAuthRefused:
  case kStaErrBuild:
  case kStaErrStopped:
    return RetryClass::Permanent;
  case kStaErrNotFound:
  case kStaErrTimeout:
  case kStaErrNoAnswer:
  case kStaErrStartRefused:
  case kStaErrAssocRefused:
  case kStaErrDisconnected:
  case kStaErrMemory:
    return RetryClass::Transient;
  case kStaErrNone:
  default:
    return disconnect != 0u ? RetryClass::Transient : RetryClass::Permanent;
  }
}

inline bool retryIsTransient(int staError, uint32_t disconnect)
{
  return retryClassifyError(staError, disconnect) == RetryClass::Transient;
}

inline const char *retryClassName(RetryClass cls)
{
  return cls == RetryClass::Transient ? "transient" : "permanent";
}

// Backoff delay (ms) for a retry step index (0-based), clamped to the last table slot.
inline uint32_t retryBackoffMs(uint32_t step)
{
  const uint32_t idx = step < kRetryBackoffSteps ? step : (kRetryBackoffSteps - 1u);
  return kRetryBackoffTableMs[idx];
}

// Compute whether the next rejoin attempt must force a fresh scan before selecting a BSS.
// Covers both post-disconnect rejoins (previous disconnect cause != 0) AND first-join
// failures that never reached association (stale scan list, no answer, timeout).
inline bool retryShouldRescanBeforeJoin(bool notOurs, uint32_t disconnect, int staError,
                                        uint64_t associatedAt, bool prevNeedRescan)
{
  if (!notOurs) return false;
  if (disconnect != 0u) return true;
  if (associatedAt != 0u) return false;
  if (prevNeedRescan) return true;
  return staError == kStaErrNotFound || staError == kStaErrNoAnswer || staError == kStaErrTimeout;
}

struct RetryDecision {
  bool shouldRetry = false;
  bool shouldRescan = false;
  RetryClass cls = RetryClass::Permanent;
  uint32_t waitMs = 0;
  uint32_t nextStep = 0;
};

// Evaluate one ended join attempt and return the complete retry/backoff/rescan decision.
// `nativeOwner`: true when airportd owns the join via SET20 (bounded to kRetryNativeMaxAttempts).
// `wasAuthorized`: true if the 802.1X/SAE port opened during this join (resets backoff step).
inline RetryDecision retryEvaluate(bool notOurs, bool nativeOwner, bool rejoinEnabled,
                                   bool wasAuthorized, uint32_t currentStep, int staError,
                                   uint32_t disconnect, uint64_t associatedAt,
                                   bool prevNeedRescan)
{
  RetryDecision d;
  d.cls = retryClassifyError(staError, disconnect);
  if (!notOurs || !rejoinEnabled || d.cls != RetryClass::Transient) {
    d.shouldRetry = false;
    d.shouldRescan = false;
    d.nextStep = wasAuthorized ? 0u : currentStep;
    return d;
  }
  const uint32_t effectiveStep = wasAuthorized ? 0u : currentStep;
  if (nativeOwner && effectiveStep >= kRetryNativeMaxAttempts) {
    d.shouldRetry = false;
    d.shouldRescan = retryShouldRescanBeforeJoin(notOurs, disconnect, staError, associatedAt, prevNeedRescan);
    d.nextStep = effectiveStep;
    return d;
  }
  d.shouldRetry = true;
  d.shouldRescan = retryShouldRescanBeforeJoin(notOurs, disconnect, staError, associatedAt, prevNeedRescan);
  d.waitMs = retryBackoffMs(effectiveStep);
  d.nextStep = effectiveStep < (kRetryBackoffSteps - 1u) ? (effectiveStep + 1u) : (kRetryBackoffSteps - 1u);
  return d;
}

}  // namespace pianowifi
