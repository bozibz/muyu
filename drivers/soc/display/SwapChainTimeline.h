// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace gopswap {

// IOMobileFramebufferLegacy::swap_wait_gated / IOMobileFramebufferAP::swap_wait options ABI:
// bit 31 requests a non-blocking poll; low mode values 0..4 and SkyLight VBlank/completion flag bits.
constexpr uint32_t kSwapWaitNonBlocking = 1u << 31;
constexpr uint32_t kSwapWaitModeMask = ~kSwapWaitNonBlocking;
constexpr uint32_t kSwapWaitBufferReleased = 0u;
// IOMobileFramebufferLegacy::swap_wait_gated completion modes 1..2 and power-on mode 3.
constexpr uint32_t kSwapWaitCompleted = 1u;
constexpr uint32_t kSwapWaitAllCompleted = 2u;
constexpr uint32_t kSwapWaitPowerOn = 3u;
// IOMobileFramebufferLegacy::swap_wait_gated power-off mode (4) and SkyLight VBlank sync bitflag (1 << 3).
constexpr uint32_t kSwapWaitPowerOff = 4u;
constexpr uint32_t kSwapWaitForVblank = 1u << 3;

// The caller's timeout is in ms and 0 sets no deadline: IOMobileFramebufferLegacy::swap_wait_gated,
// clock_interval_to_deadline(timeout, kMillisecondScale).
constexpr uint64_t kNsPerMs = 1000000ULL;

constexpr bool isPowerWaitOption(uint32_t options)
{
    const uint32_t mode = options & kSwapWaitModeMask;
    return mode == kSwapWaitPowerOn || mode == kSwapWaitPowerOff;
}

// Wrap-safe 32-bit sequence ordering across IOMobileFramebufferLegacy::swap_start_gated wraparound (UINT32_MAX -> 1).
constexpr bool seqAtLeast(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) >= 0;
}

constexpr bool seqAfter(uint32_t a, uint32_t b)
{
    return static_cast<int32_t>(a - b) > 0;
}

enum class WaitVerdict : uint8_t {
    CompleteNow,
    NonBlockingBusy,
    BlockForRetirement,
    DelegatePowerState,
    TimedOut,   // the caller's deadline passed before the swap retired or the VBlank came: kIOReturnTimeout
};

struct WaitDecision {
    WaitVerdict verdict = WaitVerdict::CompleteNow;
    uint64_t waitBudgetNs = 0;   // BlockForRetirement: the caller's timeout; 0 waits without a deadline
    uint64_t vblankCount = 0;
    uint64_t vblankTimestampNs = 0;
};

// A swap is complete once the family completed, dropped or aborted that swap itself. Completions come out of submission order (the
// family puts priority swaps at the head of its queue, and a swap with no render fence passes one that waits for its renderer), so no
// single "last completed" number can stand for the swaps before it.
struct SwapChainTimeline {
    static constexpr unsigned kOutstanding = 64;   // the family keeps far fewer swaps queued and in flight
    uint32_t submittedSwapID = 0;
    uint32_t activeScanoutSwapID = 0;
    bool deferRelbuf = false;
    uint32_t outstanding[kOutstanding]{};   // submitted and not finished; 0: a free entry
    unsigned outstandingCount = 0;
    uint64_t evicted = 0;      // outstanding swaps forgotten to make room
    uint64_t reconciled = 0;   // outstanding swaps an idle pipeline finished without their own completion
    uint64_t vblankCount = 0;
    uint64_t lastVblankTimestampNs = 0;
    bool hasSubmitted = false;

    constexpr void reset()
    {
        *this = SwapChainTimeline{};
    }

    constexpr void setActiveScanout(uint32_t swapID)
    {
        activeScanoutSwapID = swapID;
    }

    constexpr void setDeferRelbuf(bool enabled)
    {
        deferRelbuf = enabled;
    }

    constexpr bool isOutstanding(uint32_t swapID) const
    {
        if (!swapID)
            return false;
        for (uint32_t id : outstanding) {
            if (id == swapID)
                return true;
        }
        return false;
    }

    constexpr void noteSubmit(uint32_t swapID)
    {
        if (!swapID)
            return;
        if (!hasSubmitted || seqAfter(swapID, submittedSwapID)) {
            submittedSwapID = swapID;
            hasSubmitted = true;
        }
        if (isOutstanding(swapID))
            return;
        if (outstandingCount == kOutstanding) {
            unsigned oldest = 0;
            for (unsigned i = 1; i < kOutstanding; ++i) {
                if (seqAfter(outstanding[oldest], outstanding[i]))
                    oldest = i;
            }
            outstanding[oldest] = 0;
            --outstandingCount;
            ++evicted;
        }
        for (uint32_t &id : outstanding) {
            if (!id) {
                id = swapID;
                ++outstandingCount;
                return;
            }
        }
    }

    constexpr void rollbackSubmit(uint32_t failedSwapID, uint32_t prevSubmitted, bool prevHadSubmitted)
    {
        noteFinished(failedSwapID);
        if (failedSwapID && hasSubmitted && submittedSwapID == failedSwapID) {
            submittedSwapID = prevSubmitted;
            hasSubmitted = prevHadSubmitted;
        }
    }

    constexpr void noteFinished(uint32_t swapID, uint64_t latchTimestampNs = 0)
    {
        if (latchTimestampNs > lastVblankTimestampNs)
            lastVblankTimestampNs = latchTimestampNs;
        if (!swapID)
            return;
        for (uint32_t &id : outstanding) {
            if (id == swapID) {
                id = 0;
                --outstandingCount;
                return;
            }
        }
    }

    // Nothing queued, in flight or being submitted: whatever is still outstanding finished unseen.
    constexpr void reconcileIdleQueue()
    {
        reconciled += outstandingCount;
        for (uint32_t &id : outstanding)
            id = 0;
        outstandingCount = 0;
    }

    constexpr bool retired(uint32_t swapID) const
    {
        return hasSubmitted && seqAtLeast(submittedSwapID, swapID) && !isOutstanding(swapID);
    }

    constexpr void noteVblank(uint64_t hwSeq, uint64_t edgeTimestampNs)
    {
        if (hwSeq > vblankCount)
            vblankCount = hwSeq;
        else
            ++vblankCount;
        if (edgeTimestampNs > lastVblankTimestampNs)
            lastVblankTimestampNs = edgeTimestampNs;
    }

    static constexpr uint64_t computeWaitBudgetNs(uint32_t timeoutMs) { return uint64_t(timeoutMs) * kNsPerMs; }

    constexpr WaitDecision evaluate(uint32_t targetSwapID, uint32_t options, uint32_t timeoutMs,
                                    uint64_t entryVblankCount, bool queueActive, bool deadlinePassed = false) const
    {
        WaitDecision out = decide(targetSwapID, options, timeoutMs, entryVblankCount, queueActive);
        if (out.verdict == WaitVerdict::BlockForRetirement && deadlinePassed)
            out.verdict = WaitVerdict::TimedOut;
        return out;
    }

private:
    constexpr WaitDecision decide(uint32_t targetSwapID, uint32_t options, uint32_t timeoutMs,
                                  uint64_t entryVblankCount, bool queueActive) const
    {
        WaitDecision out{};
        out.vblankCount = vblankCount;
        out.vblankTimestampNs = lastVblankTimestampNs;

        if (isPowerWaitOption(options)) {
            out.verdict = WaitVerdict::DelegatePowerState;
            return out;
        }

        const bool nonBlocking = (options & kSwapWaitNonBlocking) != 0;
        const uint32_t mode = options & kSwapWaitModeMask;

        if (targetSwapID != 0) {
            // Zero-copy flip keeps the currently latched surface on DPU scanout for the full frame: defer buffer-release
            // retirement (mode 0) until replaced by the next flip, forcing WindowServer into triple buffering while
            // letting completion queries (mode 1/2) and retired swaps proceed immediately.
            if (deferRelbuf && activeScanoutSwapID != 0 && targetSwapID == activeScanoutSwapID &&
                mode == kSwapWaitBufferReleased) {
                if (nonBlocking) {
                    out.verdict = WaitVerdict::NonBlockingBusy;
                    return out;
                }
                out.verdict = WaitVerdict::BlockForRetirement;
                out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
                return out;
            }
            // A finished swapID succeeds at once across all SkyLight option modes and flag bits.
            if (retired(targetSwapID)) {
                out.verdict = WaitVerdict::CompleteNow;
                return out;
            }
            const bool inFlight = isOutstanding(targetSwapID) ||
                                  (queueActive && (!hasSubmitted || seqAtLeast(submittedSwapID, targetSwapID)));
            if (inFlight) {
                if (nonBlocking) {
                    out.verdict = WaitVerdict::NonBlockingBusy;
                    return out;
                }
                out.verdict = WaitVerdict::BlockForRetirement;
                out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
                return out;
            }
            out.verdict = WaitVerdict::CompleteNow;
            return out;
        }

        const bool pipelineIdle = !queueActive && !outstandingCount;
        if (mode == kSwapWaitAllCompleted) {
            if (pipelineIdle) {
                out.verdict = WaitVerdict::CompleteNow;
                return out;
            }
            if (nonBlocking) {
                out.verdict = WaitVerdict::NonBlockingBusy;
                return out;
            }
            out.verdict = WaitVerdict::BlockForRetirement;
            out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
            return out;
        }

        if (mode > kSwapWaitPowerOff) {
            if (nonBlocking) {
                out.verdict = pipelineIdle ? WaitVerdict::CompleteNow : WaitVerdict::NonBlockingBusy;
                return out;
            }
            if (vblankCount > entryVblankCount) {
                out.verdict = WaitVerdict::CompleteNow;
                return out;
            }
            out.verdict = WaitVerdict::BlockForRetirement;
            out.waitBudgetNs = computeWaitBudgetNs(timeoutMs);
            return out;
        }

        out.verdict = WaitVerdict::CompleteNow;
        return out;
    }
};

enum class PresentSource : uint8_t {
    HardwareLatch = 0,
    HardwareVsync = 1,
    FamilyTime = 2,
    NowFallback = 3,
};

struct PresentTimestampResult {
    uint64_t timestampAbs = 0;
    PresentSource source = PresentSource::NowFallback;
    bool clamped = false;
};

// Resolve presentation timestamp for RelbufInfo / SwapInfo notifications from hardware DPU
// latch or INTF1 VSync timestamps with strict freshness and monotonicity bounds.
struct PresentFeedbackTracker {
    uint64_t lastPresentedAbs = 0;
    uint64_t hwLatchCount = 0;
    uint64_t hwVsyncCount = 0;
    uint64_t softFallbackCount = 0;
    uint64_t clampedCount = 0;

    constexpr void reset()
    {
        *this = PresentFeedbackTracker{};
    }

    constexpr PresentTimestampResult resolve(uint64_t latchAbs, uint64_t vsyncAbs,
                                             uint64_t familyTimeAbs, uint64_t nowAbs,
                                             uint64_t periodAbs, bool hwVsyncLive)
    {
        const uint64_t latchMaxAge = periodAbs ? 2ull * periodAbs : 0ull;
        const uint64_t vsyncMaxAge = periodAbs ? 2ull * periodAbs : 0ull;
        uint64_t chosen = 0;
        PresentSource src = PresentSource::NowFallback;

        const bool vsyncFresh = hwVsyncLive && vsyncAbs != 0 && vsyncAbs <= nowAbs &&
                                (!vsyncMaxAge || (nowAbs - vsyncAbs) <= vsyncMaxAge);
        const bool latchFresh = hwVsyncLive && latchAbs != 0 && latchAbs <= nowAbs &&
                                (!latchMaxAge || (nowAbs - latchAbs) <= latchMaxAge) &&
                                !(vsyncFresh && vsyncAbs > latchAbs && periodAbs &&
                                  (vsyncAbs - latchAbs) > periodAbs);

        if (latchFresh) {
            chosen = latchAbs;
            src = PresentSource::HardwareLatch;
        } else if (vsyncFresh) {
            chosen = vsyncAbs;
            src = PresentSource::HardwareVsync;
        } else if (familyTimeAbs != 0 && familyTimeAbs <= nowAbs &&
                   (!vsyncMaxAge || (nowAbs - familyTimeAbs) <= vsyncMaxAge)) {
            chosen = familyTimeAbs;
            src = PresentSource::FamilyTime;
        } else {
            chosen = nowAbs;
            src = PresentSource::NowFallback;
        }

        bool clamped = false;
        if (lastPresentedAbs != 0 && chosen < lastPresentedAbs) {
            chosen = lastPresentedAbs;
            clamped = true;
            ++clampedCount;
        }
        lastPresentedAbs = chosen;

        switch (src) {
        case PresentSource::HardwareLatch:
            ++hwLatchCount;
            break;
        case PresentSource::HardwareVsync:
            ++hwVsyncCount;
            break;
        case PresentSource::FamilyTime:
        case PresentSource::NowFallback:
            ++softFallbackCount;
            break;
        }

        return {chosen, src, clamped};
    }
};

// Convert a mach_absolute_time timestamp into mach_continuous_time using a paired (nowAbs, nowCont) sample.
// SwapInfo::words[0] (Presentation_time) is converted cont -> abs by IOMobileFramebuffer.framework
// (_kern_egest_timestamp), matching Requested_presentation (words[2]); writing raw absolute time
// corrupts CoreAnimation pacing after the first sleep/wake cycle (nowCont > nowAbs).
constexpr uint64_t absToContinuous(uint64_t absTs, uint64_t nowAbs, uint64_t nowCont)
{
    if (!absTs)
        return 0ULL;
    if (nowCont <= nowAbs)
        return absTs;
    const uint64_t asleep = nowCont - nowAbs;
    return (absTs > UINT64_MAX - asleep) ? UINT64_MAX : (absTs + asleep);
}

struct RelbufAction {
    uint32_t releasePrevSwapID = 0;   // previous scanout swapID to dispatch relbuf for (0: none)
    bool releaseCurrentSwap = false;  // whether to dispatch relbuf for current swapID
};

// Decide which swap ID(s) receive iomfbRelbufInfoDispatch when swapID finishes on the work loop.
// When deferRelbuf is active and a new base surface latched onto DPU scanout, hold swapID in
// scanoutSwapID and release the previously scanned-out swap; cursor-only flips keep scanoutSwapID
// intact while releasing themselves immediately; boot-back or disabling deferRelbuf flushes scanoutSwapID.
constexpr RelbufAction planRelbufDispatch(bool deferRelbuf, bool flipLatched, bool bootBacked,
                                          bool dropped, uint32_t swapID, uint32_t &scanoutSwapID)
{
    RelbufAction act{};
    if (!swapID)
        return act;
    if (deferRelbuf && flipLatched && !dropped) {
        const uint32_t prev = scanoutSwapID;
        scanoutSwapID = swapID;
        if (prev && prev != swapID)
            act.releasePrevSwapID = prev;
        return act;
    }
    if (scanoutSwapID && (!deferRelbuf || bootBacked)) {
        const uint32_t prev = scanoutSwapID;
        scanoutSwapID = 0;
        if (prev != swapID)
            act.releasePrevSwapID = prev;
    }
    if (!dropped)
        act.releaseCurrentSwap = true;
    return act;
}

}  // namespace gopswap
