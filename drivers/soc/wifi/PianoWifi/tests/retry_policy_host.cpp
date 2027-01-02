// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test for WifiRetryPolicy.h and WifiJoinRequest::rearm(..., extraWaitMs).
#include "WifiRetryPolicy.h"
#include "WifiUserControl.h"
#include <cstdio>
#include <cstring>

using namespace pianowifi;

static unsigned gChecks = 0;
static unsigned gFailures = 0;

#define CHECK(cond)                                                          \
  do {                                                                       \
    ++gChecks;                                                               \
    if (!(cond)) {                                                           \
      std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);   \
      ++gFailures;                                                           \
    }                                                                        \
  } while (0)

static void testErrorClassification()
{
  CHECK(retryClassifyError(kStaErrNoProfile, 0) == RetryClass::Permanent);
  CHECK(retryClassifyError(kStaErrSecurity, 0) == RetryClass::Permanent);
  CHECK(retryClassifyError(kStaErrAuthRefused, 0) == RetryClass::Permanent);
  CHECK(retryClassifyError(kStaErrBuild, 0) == RetryClass::Permanent);
  CHECK(retryClassifyError(kStaErrStopped, 0) == RetryClass::Permanent);

  CHECK(retryClassifyError(kStaErrNotFound, 0) == RetryClass::Transient);
  CHECK(retryClassifyError(kStaErrTimeout, 0) == RetryClass::Transient);
  CHECK(retryClassifyError(kStaErrNoAnswer, 0) == RetryClass::Transient);
  CHECK(retryClassifyError(kStaErrStartRefused, 0) == RetryClass::Transient);
  CHECK(retryClassifyError(kStaErrAssocRefused, 0) == RetryClass::Transient);
  CHECK(retryClassifyError(kStaErrDisconnected, 0) == RetryClass::Transient);
  CHECK(retryClassifyError(kStaErrMemory, 0) == RetryClass::Transient);

  CHECK(retryClassifyError(kStaErrNone, 0) == RetryClass::Permanent);
  CHECK(retryClassifyError(kStaErrNone, kStaDiscBeaconMiss) == RetryClass::Transient);
  CHECK(std::strcmp(retryClassName(RetryClass::Transient), "transient") == 0);
  CHECK(std::strcmp(retryClassName(RetryClass::Permanent), "permanent") == 0);
}

static void testFirstJoinRescan()
{
  // First join fails before association with stale/missing AP or timeout -> must force rescan.
  CHECK(retryShouldRescanBeforeJoin(true, 0, kStaErrNotFound, 0, false));
  CHECK(retryShouldRescanBeforeJoin(true, 0, kStaErrNoAnswer, 0, false));
  CHECK(retryShouldRescanBeforeJoin(true, 0, kStaErrTimeout, 0, false));
  // Permanent error without prior rescan request does not force rescan.
  CHECK(!retryShouldRescanBeforeJoin(true, 0, kStaErrAuthRefused, 0, false));
  // Post-disconnect always rescans.
  CHECK(retryShouldRescanBeforeJoin(true, kStaDiscDeauth, kStaErrDisconnected, 1234, false));
  // User stop clears rescan requirement.
  CHECK(!retryShouldRescanBeforeJoin(false, kStaDiscDeauth, kStaErrDisconnected, 1234, true));
  // Prior rescan request stays sticky across pre-assoc failure.
  CHECK(retryShouldRescanBeforeJoin(true, 0, kStaErrStartRefused, 0, true));
  // Reaching association clears sticky rescan when disconnect == 0.
  CHECK(!retryShouldRescanBeforeJoin(true, 0, kStaErrNone, 5000, true));
}

static void testNativeRetryBudgetAndBackoff()
{
  uint32_t step = 0;
  uint64_t totalBackoff = 0;
  for (uint32_t i = 0; i < kRetryNativeMaxAttempts; ++i) {
    const RetryDecision d = retryEvaluate(true, true, true, false, step, kStaErrNotFound, 0, 0, false);
    CHECK(d.shouldRetry && d.shouldRescan && d.cls == RetryClass::Transient);
    CHECK(d.waitMs == retryBackoffMs(i));
    totalBackoff += d.waitMs;
    step = d.nextStep;
  }
  CHECK(totalBackoff == 2000u + 5000u + 10000u + 20000u + 30000u);
  // 6th native attempt stops cleanly.
  const RetryDecision capped = retryEvaluate(true, true, true, false, step, kStaErrNotFound, 0, 0, false);
  CHECK(!capped.shouldRetry);

  // Authorized port resets backoff step even after hitting the cap.
  const RetryDecision afterAuth = retryEvaluate(true, true, true, true, step, kStaErrDisconnected, kStaDiscBeaconMiss, 9999, false);
  CHECK(afterAuth.shouldRetry && afterAuth.waitMs == 2000u && afterAuth.nextStep == 1u && afterAuth.shouldRescan);

  // Permanent error never retries even at step 0.
  const RetryDecision perm = retryEvaluate(true, true, true, false, 0, kStaErrAuthRefused, 0, 0, false);
  CHECK(!perm.shouldRetry && perm.cls == RetryClass::Permanent);
  const RetryDecision sec = retryEvaluate(true, true, true, false, 0, kStaErrSecurity, 0, 0, false);
  CHECK(!sec.shouldRetry && sec.cls == RetryClass::Permanent);

  // User stop never retries.
  const RetryDecision stop = retryEvaluate(false, true, true, false, 0, kStaErrNotFound, 0, 0, false);
  CHECK(!stop.shouldRetry);
}

static void testRearmDeadlineExtendsForBackoff()
{
  WifiJoinRequest req;
  req.accept(7, 1000, 1);
  req.consume(1100);
  CHECK(req.finish(7, 2, 1200, 1));
  // Rearm with 20 s backoff wait: deadline must cover both backoff and kAcceptTimeoutMs.
  const uint64_t waitMs = retryBackoffMs(3);
  req.rearm(2000, 1, waitMs);
  CHECK(req.deadline == 2000u + waitMs + WifiJoinRequest::kAcceptTimeoutMs);
  CHECK(req.result(2000 + waitMs + WifiJoinRequest::kAcceptTimeoutMs - 1u) == 0u);
  CHECK(req.result(2000 + waitMs + WifiJoinRequest::kAcceptTimeoutMs) == 9u);
  // Default 2-arg call keeps prior behavior unchanged.
  req.rearm(5000, 2);
  CHECK(req.deadline == 5000u + WifiJoinRequest::kAcceptTimeoutMs);
  // Saturating add clamps to UINT64_MAX instead of wrapping on extreme timestamps/waits.
  req.rearm(UINT64_MAX - 10u, 2, 100u);
  CHECK(req.deadline == UINT64_MAX);
  CHECK(req.result(UINT64_MAX - 1u) == 0u);
  req.rearm(UINT64_MAX - WifiJoinRequest::kAcceptTimeoutMs + 1u, 2, 0u);
  CHECK(req.deadline == UINT64_MAX);
  req.rearm(1000u, 2, UINT64_MAX);
  CHECK(req.deadline == UINT64_MAX);
}

int main()
{
  testErrorClassification();
  testFirstJoinRescan();
  testNativeRetryBudgetAndBackoff();
  testRearmDeadlineExtendsForBackoff();
  if (gFailures) {
    std::fprintf(stderr, "FAIL: retry_policy_host (%u/%u failed)\n", gFailures, gChecks);
    return 1;
  }
  std::printf("PASS: retry_policy_host (%u checks)\n", gChecks);
  return 0;
}
