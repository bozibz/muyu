// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for NativeAdrenoMailbox.h adaptive backoff policy and telemetry.
#include <cstdio>
#include <cstdlib>
#include "NativeAdrenoMailbox.h"

namespace {
unsigned gChecks = 0;
void check(bool ok, const char *expr, int line)
{
    ++gChecks;
    if (!ok) {
        std::fprintf(stderr, "FAIL line %d: %s\n", line, expr);
        std::exit(1);
    }
}
#define CHECK(x) check((x), #x, __LINE__)
} // namespace

int main()
{
    using namespace native_adreno_mailbox;

    // Clamping: 1..64 ms (upper limit clamped to 64 ms; default enabled at 64 ms).
    CHECK(kMaxBackoffMsLimit == 64u);
    CHECK(kDefaultBackoffMs == 64u);
    CHECK(adaptiveEnabled(kDefaultBackoffMs));
    CHECK(clampBackoffMaxMs(-5) == 1u);
    CHECK(clampBackoffMaxMs(0) == 1u);
    CHECK(clampBackoffMaxMs(1) == 1u);
    CHECK(clampBackoffMaxMs(4) == 4u);
    CHECK(clampBackoffMaxMs(16) == 16u);
    CHECK(clampBackoffMaxMs(64) == 64u);
    CHECK(clampBackoffMaxMs(65) == 64u);
    CHECK(clampBackoffMaxMs(1000) == 64u);
    CHECK(clampBackoffMaxMs(5000) == 64u);

    CHECK(!adaptiveEnabled(0u));
    CHECK(!adaptiveEnabled(1u));
    CHECK(adaptiveEnabled(2u));
    CHECK(adaptiveEnabled(4u));
    CHECK(adaptiveEnabled(16u));
    CHECK(adaptiveEnabled(100u));

    // Legacy mode (maxMs == 1): stays pinned at 1 ms.
    Backoff legacy{};
    for (int i = 0; i < 10; ++i) {
        CHECK(legacy.nextSleepMs(1u) == 1u);
        legacy.onIdle(1u);
    }
    CHECK(legacy.currentMs == 1u);
    CHECK(legacy.idleRounds == 0u);

    // Adaptive backoff doubles from 1 ms to maxMs = 64 ms and saturates (even if caller passes >64).
    Backoff b{};
    CHECK(b.nextSleepMs(100u) == 1u);
    b.onWaitDone(true, false, false, 100u);
    CHECK(b.nextSleepMs(100u) == 2u);
    b.onWaitDone(true, false, false, 100u);
    CHECK(b.nextSleepMs(100u) == 4u);
    b.onWaitDone(true, false, false, 100u);
    CHECK(b.nextSleepMs(100u) == 8u);
    b.onWaitDone(true, false, false, 100u);
    CHECK(b.nextSleepMs(100u) == 16u);
    b.onWaitDone(true, false, false, 100u);
    CHECK(b.nextSleepMs(100u) == 32u);
    b.onWaitDone(true, false, false, 100u);
    CHECK(b.nextSleepMs(100u) == 64u);
    b.onWaitDone(true, false, false, 100u);
    CHECK(b.nextSleepMs(100u) == 64u);
    CHECK(b.currentMs == 64u);
    CHECK(b.idleRounds == 7u);

    // Lowering cap dynamically (e.g. 64 -> 16 -> 4) clamps nextSleepMs immediately.
    CHECK(b.nextSleepMs(16u) == 16u);
    CHECK(b.nextSleepMs(4u) == 4u);
    b.onIdle(4u);
    CHECK(b.currentMs == 4u);

    // Early wakeup via IOLockWakeup (timedOut == false): resets to 1 ms and does NOT run onIdle().
    b.onWaitDone(false, false, false, 16u);
    CHECK(b.currentMs == 1u);
    CHECK(b.idleRounds == 0u);
    CHECK(b.nextSleepMs(16u) == 1u);

    // Pending request when wait finishes (hasNewRequest == true): resets to 1 ms and does NOT run onIdle().
    b.onWaitDone(true, false, false, 16u);
    b.onWaitDone(true, false, false, 16u);
    CHECK(b.currentMs == 4u && b.idleRounds == 2u);
    b.onWaitDone(true, true, false, 16u);
    CHECK(b.currentMs == 1u && b.idleRounds == 0u);

    // Owner change when wait finishes (ownerChanged == true): resets to 1 ms and does NOT run onIdle().
    b.onWaitDone(true, false, false, 16u);
    CHECK(b.currentMs == 2u && b.idleRounds == 1u);
    b.onWaitDone(true, false, true, 16u);
    CHECK(b.currentMs == 1u && b.idleRounds == 0u);

    // Request resets backoff back to 1 ms immediately.
    b.onWaitDone(true, false, false, 16u);
    CHECK(b.currentMs == 2u);
    b.onRequest();
    CHECK(b.currentMs == 1u);
    CHECK(b.idleRounds == 0u);
    CHECK(b.activeRequests == 1u);
    CHECK(b.nextSleepMs(16u) == 1u);

    // Overflow / cap safety at 64 ms limit.
    Backoff hi{};
    hi.currentMs = 48u;
    hi.onIdle(64u);
    CHECK(hi.currentMs == 64u);
    hi.onIdle(64u);
    CHECK(hi.currentMs == 64u);

    // Switching cap back to 1 resets state cleanly.
    hi.onIdle(1u);
    CHECK(hi.currentMs == 1u && hi.idleRounds == 0u);

    // Call counter and monotonic max latency tracking (in us).
    Stats st{};
    CHECK(st.callCount() == 0u && st.maxLatencyUs() == 0u);
    st.recordCall(120u);
    CHECK(st.callCount() == 1u && st.maxLatencyUs() == 120u);
    st.recordCall(45u);
    CHECK(st.callCount() == 2u && st.maxLatencyUs() == 120u);
    st.recordCall(0u);
    CHECK(st.callCount() == 3u && st.maxLatencyUs() == 120u);
    st.recordCall(350u);
    CHECK(st.callCount() == 4u && st.maxLatencyUs() == 350u);

    std::printf("muyu_mailbox_backoff_host: PASS (%u checks)\n", gChecks);
    return 0;
}
