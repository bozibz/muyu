// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gopfence {

enum PollMode : uint32_t { Unavailable, Legacy, Deadline };
constexpr uint32_t kPollNs = 1000000;
constexpr uint32_t kIrqGuardNs = 10000000;
// Bounded per-call slice for synchronous GPU hold/frame waits so a display power-off
// request (fPanelPower.request(false)) aborts promptly instead of stalling panelSleep()
// behind a full 2000 ms GPU fence timeout during GPU suspend.
constexpr uint32_t kPowerAbortSliceMs = 20u;

constexpr bool deadlineControlAvailable(uint32_t modeHz, uint32_t publishedHz, bool flip, bool fences)
{
    (void)modeHz;
    return publishedHz >= 120 && flip && fences;
}

struct Result {
    bool answered;
    bool retired;
    bool timedOut;
    bool aborted = false;
};

constexpr uint32_t nextWaitSliceMs(uint64_t elapsedMs, uint32_t budgetMs, uint32_t sliceMs = kPowerAbortSliceMs)
{
    if (elapsedMs >= budgetMs)
        return 0u;
    const uint64_t rem = uint64_t(budgetMs) - elapsedMs;
    const uint32_t step = sliceMs ? sliceMs : budgetMs;
    return rem < step ? static_cast<uint32_t>(rem) : step;
}

enum class HoldWaitOutcome : uint8_t {
    Drained = 0,
    TimedOut = 1,
    NotReady = 2,
    Aborted = 3,
};

// Bounded-slice GPU display-hold wait: checks shouldAbort() before every slice and after any
// per-slice timeout so display power-off short-circuits immediately instead of blocking for
// the full budgetMs (e.g. 2000 ms) while GPU is suspending.
template <class CallSlice, class ElapsedMs, class ShouldAbort>
HoldWaitOutcome waitHoldChunked(uint32_t budgetMs, CallSlice callSlice, ElapsedMs elapsedMs,
                                ShouldAbort shouldAbort, uint32_t sliceMs = kPowerAbortSliceMs)
{
    if (shouldAbort())
        return HoldWaitOutcome::Aborted;
    for (;;) {
        const uint64_t waited = elapsedMs();
        const uint32_t chunk = nextWaitSliceMs(waited, budgetMs, sliceMs);
        if (!chunk)
            return shouldAbort() ? HoldWaitOutcome::Aborted : HoldWaitOutcome::TimedOut;
        const HoldWaitOutcome st = callSlice(chunk);
        if (st == HoldWaitOutcome::Drained || st == HoldWaitOutcome::NotReady)
            return st;
        if (shouldAbort())
            return HoldWaitOutcome::Aborted;
        if (elapsedMs() >= budgetMs)
            return HoldWaitOutcome::TimedOut;
    }
}

// Keep the original ring sequence in both arms. A missing provider before the
// first read differs from a provider that stops answering with a fence pending.
// Abortable variant: exits immediately with aborted=true when shouldAbort() trips
// (e.g. fPanelPower.request(false) or shutdown).
template <class Read, class Elapsed, class Sleep, class ShouldAbort>
Result waitWithAbort(uint32_t fence, uint64_t budgetNs, bool deadline, Read read, Elapsed elapsed, Sleep sleep,
                     ShouldAbort shouldAbort, uint32_t pollNs = kPollNs)
{
    bool answered = false;
    uint32_t retired = 0;
    if (shouldAbort())
        return {false, false, false, true};
    while (read(&retired)) {
        answered = true;
        if (static_cast<int32_t>(retired - fence) >= 0)
            return {true, true, false, false};
        if (shouldAbort())
            return {answered, false, false, true};
        const uint64_t waited = elapsed();
        if (waited >= budgetNs)
            return {true, false, true, false};
        const uint64_t remaining = budgetNs - waited;
        sleep((deadline || pollNs > kPollNs) && remaining < pollNs ? static_cast<uint32_t>(remaining) : pollNs);
        if (shouldAbort())
            return {answered, false, false, true};
    }
    return {answered, false, false, shouldAbort()};
}

template <class Read, class Elapsed, class Sleep>
Result wait(uint32_t fence, uint64_t budgetNs, bool deadline, Read read, Elapsed elapsed, Sleep sleep,
            uint32_t pollNs = kPollNs)
{
    return waitWithAbort(fence, budgetNs, deadline, read, elapsed, sleep, [] { return false; }, pollNs);
}

} // namespace gopfence
