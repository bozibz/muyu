// SPDX-License-Identifier: BSD-2-Clause-Patent
// The fixed refresh contract of NativeGopDisplay (boot-arg native-gop-display-120=1):
// the numbers the driver gives macOS 27.3 for one rate, so that every interface WindowServer reads tells the same rate.
//   - the timing element (TimingElements, raw +56 = Hz << 16): QuartzCore's mode refresh, CGDisplayModeGetRefreshRate;
//   - IOMobileFramebufferLegacy::get_timing_attributes_gated (27.3 vtable slot 423): the family's own one returns 1/60 s whatever the
//     mode (min interval 0x04444444 in 32.32 seconds, max the same or 1/24 s); its setDisplayRefreshProperties() publishes what the
//     slot returns as the registry dictionary IOMFBDisplayRefresh, whose displayMinRefreshInterval QuartzCore's
//     AppleDisplay::update_display_limits stores and AppleInternalDisplay::heartbeat_rate falls back to;
//   - the VBL tick, on absolute deadlines one period apart (a relative re-arm drifts by the work loop's latency every tick).
// Portable (no kernel headers): NativeGopDisplay.cpp is the kernel side, tests/gop_host.cpp the host test.
#pragma once
#include <stdint.h>

namespace goprefresh {

// IOMFB::RefreshTimingAttributes as 27.3's IOMobileFramebufferLegacy::get_timing_attributes_gated (0xfffffe000ac32880) fills it:
// six 64-bit words, pairs of (32.32 fixed-point seconds, mach absolute time): the minimum interval, the maximum, the step.
enum : unsigned { kMinFixed, kMinAbs, kMaxFixed, kMaxAbs, kStepFixed, kStepAbs, kWords };

// One period in 32.32 seconds, rounded down as the family's constants are (60 Hz: 0x04444444, 24 Hz: 0x0aaaaaaa).
constexpr uint64_t periodFixed(uint32_t hz) { return hz ? (uint64_t(1) << 32) / hz : 0; }
// One period in nanoseconds (the family converts 1/60 s as 16666666 ns).
constexpr uint64_t periodNs(uint32_t hz) { return hz ? 1000000000ull / hz : 0; }

// A fixed rate: minimum = maximum = one period, no step (no adaptive sync, no ProMotion range: the panel's mode is fixed).
// nsToAbs converts nanoseconds to mach absolute time. False without a rate.
template <class NsToAbs> bool fixedAttributes(uint32_t hz, NsToAbs nsToAbs, uint64_t words[kWords])
{
    if (!hz)
        return false;
    const uint64_t fixed = periodFixed(hz), abs = nsToAbs(periodNs(hz));
    words[kMinFixed] = fixed;
    words[kMinAbs] = abs;
    words[kMaxFixed] = fixed;
    words[kMaxAbs] = abs;
    words[kStepFixed] = 0;
    words[kStepAbs] = 0;
    return true;
}

// Opt-in VRR range (native-gop-display-vrr-min-hz): min = one maxHz period, max = one minHz period, step = one maxHz period.
// Valid when maxHz is in 30..240 and minHz is in 24..<maxHz.
template <class NsToAbs> bool vrrAttributes(uint32_t minHz, uint32_t maxHz, NsToAbs nsToAbs, uint64_t words[kWords])
{
    if (maxHz < 30 || maxHz > 240 || minHz < 24 || minHz >= maxHz)
        return false;
    const uint64_t minFixed = periodFixed(maxHz), minAbs = nsToAbs(periodNs(maxHz));
    const uint64_t maxFixed = periodFixed(minHz), maxAbs = nsToAbs(periodNs(minHz));
    words[kMinFixed] = minFixed;
    words[kMinAbs] = minAbs;
    words[kMaxFixed] = maxFixed;
    words[kMaxAbs] = maxAbs;
    words[kStepFixed] = minFixed;
    words[kStepAbs] = minAbs;
    return true;
}

// Scaling limit policy for IOMFBScalingLimits (native-gop-display-hwscale / native-gop-hw-scale).
enum class HwScaleMode : uint32_t {
    kOmit = 0u,      // omit IOMFBScalingLimits
    kScale4x = 1u,   // default 4/4 scaling limits (existing behavior)
    kGpu1x = 2u,     // advertise 1/1 limits so Metal GPU composites HiDPI (matches x1e-iomfb-hwscale=2)
};

constexpr HwScaleMode parseHwScaleMode(uint32_t raw)
{
    if (raw == 0u)
        return HwScaleMode::kOmit;
    if (raw == 2u)
        return HwScaleMode::kGpu1x;
    return HwScaleMode::kScale4x;
}

constexpr uint32_t scalingLimitValue(HwScaleMode mode)
{
    return mode == HwScaleMode::kGpu1x ? 1u : mode == HwScaleMode::kScale4x ? 4u : 0u;
}

// Guard against a stale WorkLoop timer expiry arriving immediately after set_digital_out_mode
// (or async refresh commit) re-arms fVBLDue into the future.
constexpr bool staleVblPending(uint64_t due, uint64_t now)
{
    return due != 0 && now < due;
}

// The VBL tick's next absolute deadline. due: the current one (0: none armed), now, period (all mach absolute time).
//   - none armed: one period from now;
//   - one still ahead (a swap submitted mid-period calls swap_begin_gated, which re-arms): kept, the phase does not move;
//   - one passed (the tick fired, or the work loop was late): the next on the same grid after now, skipping the missed ones (no
//     burst of catch-up ticks); more than 8 periods behind (a stop, a long stall): a fresh grid from now.
constexpr uint64_t nextDeadline(uint64_t due, uint64_t now, uint64_t period)
{
    if (!period)
        return now;
    if (!due || (now > due && now - due > 8 * period))
        return now + period;
    if (due > now)
        return due;
    return due + ((now - due) / period + 1) * period;
}

// Two-phase wait deadline for a timedHeld swap, replacing the old effPeriod/2 (240/s) poll:
//   - Phase 1 (fresh hardware VSync anchor within 16 periods): wait until the next hardware VSync edge on that grid.
//   - Phase 2 (hw-vsync inactive or stale): fall back to one full period instead of half a period.
// The resulting delay is clamped to [minWaitAbs, maxWaitAbs] (preventing both busy loops and unbounded sleeps).
constexpr uint64_t timedHeldDeadlineAbs(uint64_t nowAbs, uint64_t lastVsyncAbs, uint64_t periodAbs,
                                        uint64_t minWaitAbs, uint64_t maxWaitAbs)
{
    uint64_t waitAbs = periodAbs;
    if (periodAbs && lastVsyncAbs && nowAbs >= lastVsyncAbs) {
        const uint64_t elapsed = nowAbs - lastVsyncAbs;
        const uint64_t wholePeriods = elapsed / periodAbs;
        if (wholePeriods < 16 || (wholePeriods == 16 && (elapsed % periodAbs) == 0)) {
            const uint64_t nextEdge = lastVsyncAbs + (wholePeriods + 1) * periodAbs;
            waitAbs = nextEdge > nowAbs ? (nextEdge - nowAbs) : periodAbs;
        }
    }
    if (waitAbs < minWaitAbs)
        waitAbs = minWaitAbs;
    if (maxWaitAbs && waitAbs > maxWaitAbs)
        waitAbs = maxWaitAbs;
    return nowAbs + waitAbs;
}

enum class VblSource : uint8_t { Stopped = 0, HardwareVsync = 1, SoftwareTimer = 2 };

constexpr const char *vblSourceName(VblSource s)
{
    switch (s) {
    case VblSource::HardwareVsync:
        return "hw";
    case VblSource::SoftwareTimer:
        return "sw";
    case VblSource::Stopped:
    default:
        return "stopped";
    }
}

// Runtime override resolution for idle-stop (machdep.native_gop_display_vbl_idle_stop):
//   -1 (unset): preserve existing default (flipMode || bootVblIdleStop)
//    0: forced off (always-on VBL while display is lit, for live A/B)
//    1: forced on (idle-stop enabled, for live A/B)
constexpr bool resolveIdleStop(bool flipMode, bool bootVblIdleStop, int32_t runtimeOverride)
{
    if (runtimeOverride == 0)
        return false;
    if (runtimeOverride == 1)
        return true;
    return flipMode || bootVblIdleStop;
}

// Grace window (in VBL ticks) before native-gop-display-vbl-zero-client=1 stops treating a
// persistent kVsyncClients listener as active work. 8 ticks at 120 Hz (~66.7 ms) exceeds the
// inter-frame gap of 120/60/30/24 fps streams (1/2/4/5 ticks), while stopping shortly after true idle.
constexpr uint32_t kVblZeroClientGraceFrames = 8;

struct VblZeroClientGate {
    uint32_t graceLeft = 0;

    constexpr void reset() { graceLeft = 0; }

    constexpr bool evaluate(bool zeroClientEnabled, bool rawVsyncClients, bool hasSwapWork)
    {
        if (!zeroClientEnabled) {
            graceLeft = 0;
            return rawVsyncClients;
        }
        if (hasSwapWork) {
            graceLeft = kVblZeroClientGraceFrames;
            return rawVsyncClients;
        }
        if (graceLeft > 0) {
            --graceLeft;
            return rawVsyncClients;
        }
        return false;
    }
};

// Hysteresis grace window (in consecutive idle evaluations) before entering fVblIdle,
// preventing rapid idleStopped flapping across brief empty-queue gaps during active scrolling.
constexpr uint32_t kVblIdleGraceFrames = 3;

struct VblIdleHysteresis {
    uint32_t idleGraceLeft = kVblIdleGraceFrames;
    bool idle = false;

    constexpr void reset(uint32_t graceFrames = kVblIdleGraceFrames)
    {
        idleGraceLeft = graceFrames;
        idle = false;
    }

    // Returns true only on the debounced false -> true transition into idle.
    constexpr bool update(bool wantIdle, bool activeWork, uint32_t graceFrames = kVblIdleGraceFrames)
    {
        if (!wantIdle || activeWork) {
            idleGraceLeft = graceFrames;
            idle = false;
            return false;
        }
        if (idle)
            return false;
        if (idleGraceLeft > 0) {
            --idleGraceLeft;
            return false;
        }
        idle = true;
        return true;
    }
};

struct VblDecision {
    VblSource source = VblSource::Stopped;
    bool armSoftTimer = false;
    bool keepHwVsync = false;
    bool idleStopped = false;
    bool darkStopped = false;
};

// Decide whether VBL ticks come from PianoDpu's INTF1 vsync interrupt or fall back to the software timer.
// When hwIrqLive is true on the internal panel, the software timer never runs; otherwise
// the existing idle/dark software timer rules apply while preserving active VSync clients or held timed swaps.
constexpr VblDecision chooseVblSource(bool hwIrqLive, bool panelOff, bool external, bool plugged,
                                      bool idleStop, bool darkStop, unsigned refreshLeft, bool unfinished,
                                      bool waiting, bool queued, bool recentActivity,
                                      bool vsyncClients = false, bool timedHeld = false)
{
    VblDecision d;
    if (external && !plugged && !queued) {
        d.source = VblSource::Stopped;
        return d;
    }
    if (panelOff) {
        if (darkStop && !refreshLeft && !unfinished && !waiting && !queued) {
            d.source = VblSource::Stopped;
            d.darkStopped = true;
            return d;
        }
    }
    if (hwIrqLive && !external && !panelOff) {
        d.keepHwVsync = queued || waiting || refreshLeft != 0 || unfinished || recentActivity || vsyncClients || timedHeld;
        d.source = d.keepHwVsync ? VblSource::HardwareVsync : VblSource::Stopped;
        d.idleStopped = !d.keepHwVsync;
        return d;
    }
    if (idleStop && !refreshLeft && !unfinished && !vsyncClients && !timedHeld && (waiting || !queued)) {
        d.source = VblSource::Stopped;
        d.idleStopped = true;
        return d;
    }
    if (darkStop && panelOff && !refreshLeft && !unfinished && !waiting && !queued) {
        d.source = VblSource::Stopped;
        d.darkStopped = true;
        return d;
    }
    d.source = VblSource::SoftwareTimer;
    d.armSoftTimer = true;
    return d;
}

// Compute the GPU fence deadline (mach absolute time) for a frame programmed at `nowAbs` so it catches the
// next hardware vsync grid tick, minus `marginAbs` for flip/flush overhead.
constexpr uint64_t fenceDeadlineAbs(uint64_t nowAbs, uint64_t lastVsyncAbs, uint64_t periodAbs, uint64_t marginAbs)
{
    if (!periodAbs)
        return nowAbs;
    uint64_t targetVsync = 0;
    if (lastVsyncAbs && nowAbs >= lastVsyncAbs && nowAbs - lastVsyncAbs <= 120 * periodAbs) {
        targetVsync = lastVsyncAbs + ((nowAbs - lastVsyncAbs) / periodAbs + 1) * periodAbs;
    } else {
        targetVsync = nowAbs + periodAbs;
    }
    return targetVsync > marginAbs ? targetVsync - marginAbs : 0;
}

// O(1) wakeup deadline for standalone kCursor coalescing before the next VSync.
// Returns 0 (do not sleep) when period/vsync is missing, the VSync anchor is stale (> 120 periods old,
// e.g. after idle VSync stop), or the next VSync is already within leadAbs.
constexpr uint64_t cursorCoalesceWakeAbs(uint64_t nowAbs, uint64_t vsyncAbs, uint64_t periodAbs, uint64_t leadAbs)
{
    if (!periodAbs || !vsyncAbs)
        return 0;
    uint64_t nextVsync = 0;
    if (nowAbs < vsyncAbs) {
        if (vsyncAbs - nowAbs > periodAbs)
            return 0;
        nextVsync = vsyncAbs;
    } else {
        const uint64_t elapsed = nowAbs - vsyncAbs;
        if (elapsed > 120 * periodAbs)
            return 0;
        nextVsync = vsyncAbs + (elapsed / periodAbs + 1) * periodAbs;
    }
    if (nextVsync <= nowAbs || nextVsync - nowAbs <= leadAbs)
        return 0;
    return nextVsync - leadAbs;
}

struct GpuFrameWaitStep {
    uint64_t deadlineAbs = 0;
    bool allowCursorAfterTimeout = false;
    bool expired = false;
};

// Compute one bounded wait step for waitGpuFrame() in HW-cursor mode.
// - hardDeadline: start + fGpuFenceWaitMs (UINT64_MAX = unbounded).
// - firstWait: waits to the full next VSync edge (margin 0) and does NOT invoke showCursor()
//   immediately on timeout, so a tight window frame is never kicked to VSync+1 by an early
//   cursor flip and subsequent iterations wake flushAbs before each following VSync.
// - !firstWait: wakes flushAbs (1 ms) before each subsequent VSync so showCursor() keeps the
//   cursor fluid during genuinely slow (>1 frame) GPU renders, stopping cleanly at hardDeadline.
constexpr GpuFrameWaitStep planGpuFrameWaitStep(uint64_t waitNow, uint64_t lastVsyncAbs, uint64_t periodAbs,
                                                uint64_t flushAbs, uint64_t hardDeadline, bool firstWait)
{
    GpuFrameWaitStep s{};
    if (hardDeadline != UINT64_MAX && waitNow >= hardDeadline) {
        s.expired = true;
        s.deadlineAbs = hardDeadline;
        return s;
    }
    uint64_t step = firstWait
        ? fenceDeadlineAbs(waitNow, lastVsyncAbs, periodAbs, 0)
        : fenceDeadlineAbs(waitNow + flushAbs, lastVsyncAbs, periodAbs, flushAbs);
    if (step <= waitNow)
        step = periodAbs ? waitNow + periodAbs : hardDeadline;
    if (step > hardDeadline)
        step = hardDeadline;
    s.deadlineAbs = step;
    s.allowCursorAfterTimeout = !firstWait && step < hardDeadline;
    return s;
}

// Whether the GPU's clock follows this display's frames: of the lit ones (hz: their refresh rates, 0 for a dark one) the fastest, as
// WindowServer keeps time with that one; the first of two equals.
template <unsigned N> constexpr bool setsGpuClock(const uint32_t (&hz)[N], unsigned display)
{
    for (unsigned i = 0; i < N; ++i)
        if (hz[i] > hz[display] || (hz[i] == hz[display] && i < display))
            return false;
    return hz[display] != 0;
}

// Track true panel VBlank period across a 64-frame span so intermediate interrupt latencies cancel out,
// smoothing successive spans with a 3:1 exponential moving average (ported from UniXNU/GopFramebuffer 379eaa8).
constexpr uint64_t kMaxPhaseAgePeriods = 120;
constexpr uint64_t kUncalibratedMaxPhaseAgePeriods = 16;
constexpr unsigned kPeriodSpanFrames = 64;

struct VblankPeriodTracker {
    static constexpr uint32_t kCalibrationWindow = kPeriodSpanFrames;
    uint64_t windowStart = 0;
    uint64_t lastEdge = 0;
    uint32_t steps = 0;
    uint64_t periodAbs = 0;

    constexpr void breakRun()
    {
        windowStart = 0;
        lastEdge = 0;
        steps = 0;
    }

    constexpr void reset()
    {
        breakRun();
        periodAbs = 0;
    }

    constexpr bool record(uint64_t edgeAbs, uint64_t nominalAbs)
    {
        if (!nominalAbs || !edgeAbs) {
            breakRun();
            return false;
        }
        if (!lastEdge || edgeAbs <= lastEdge) {
            lastEdge = edgeAbs;
            windowStart = edgeAbs;
            steps = 0;
            return false;
        }
        const uint64_t delta = edgeAbs - lastEdge;
        if (delta < nominalAbs - nominalAbs / 8 || delta > nominalAbs + nominalAbs / 8) {
            lastEdge = edgeAbs;
            windowStart = edgeAbs;
            steps = 0;
            return false;
        }
        lastEdge = edgeAbs;
        if (++steps < kCalibrationWindow)
            return false;
        const uint64_t spanAvg = (edgeAbs - windowStart + kCalibrationWindow / 2) / kCalibrationWindow;
        periodAbs = periodAbs ? (periodAbs * 3 + spanAvg + 2) / 4 : spanAvg;
        windowStart = edgeAbs;
        steps = 0;
        return true;
    }

    // Explicit (now, last, nominal) observation matching UniXNU/GopFramebuffer PeriodEstimator::observe().
    constexpr bool observe(uint64_t now, uint64_t last, uint64_t nominal)
    {
        if (!last || now <= last || !nominal) {
            windowStart = now;
            lastEdge = now;
            steps = 0;
            return false;
        }
        const uint64_t delta = now - last;
        if (delta < nominal - nominal / 8 || delta > nominal + nominal / 8) {
            windowStart = now;
            lastEdge = now;
            steps = 0;
            return false;
        }
        if (steps == 0) {
            windowStart = last;
            lastEdge = now;
            steps = 1;
            return false;
        }
        lastEdge = now;
        if (++steps < kCalibrationWindow)
            return false;
        const uint64_t spanAvg = (now - windowStart + steps / 2) / steps;
        periodAbs = periodAbs ? (periodAbs * 3 + spanAvg + 2) / 4 : spanAvg;
        windowStart = now;
        steps = 0;
        return true;
    }

    constexpr uint64_t effective(uint64_t nominalAbs) const { return periodAbs ? periodAbs : nominalAbs; }
    constexpr bool calibrated() const { return periodAbs != 0; }
};

using PeriodEstimator = VblankPeriodTracker;

enum class PresentVerdict : uint8_t {
    Due = 0,
    DueUnphased = 1,
    EscapeLatchup = 2,
    HoldUntilEdge = 3,
    HoldForPhase = 4,
};

constexpr bool presentReady(PresentVerdict v)
{
    return v == PresentVerdict::Due || v == PresentVerdict::DueUnphased || v == PresentVerdict::EscapeLatchup;
}

struct PresentQuery {
    uint64_t nowAbs = 0;
    uint64_t nowCont = 0;
    uint64_t anchorAbs = 0;
    uint64_t periodAbs = 0;
    uint64_t horizonAbs = 0;
    uint64_t acceptedCont = 0;
    bool calibrated = false;
    bool antiLatchup = true;     // Darwin 26/27 2-frame 60 Hz latch-up breaker (native-gop-display-anti-latchup=0 disables)
    bool phasedOrdinary = false; // false on macOS 27.x: render server stamps the frame end it wants
};

// Decide whether a swap's requested presentation timestamp is due for the upcoming VBlank edge.
// Defers explicit future targets (e.g. 60 fps video) while breaking Darwin 26/27 2-frame 60 Hz latch-up
// stamps (nextEdge + (0.75..0.9375)*P) when antiLatchup is enabled (UniXNU/GopFramebuffer 379eaa8).
constexpr PresentVerdict evaluatePresent(uint64_t requestedCont, const PresentQuery &q)
{
    if (!requestedCont || !q.periodAbs || q.nowCont < q.nowAbs)
        return PresentVerdict::Due;
    const uint64_t sleepDelta = q.nowCont - q.nowAbs;
    if (requestedCont <= sleepDelta)
        return PresentVerdict::Due;
    const uint64_t targetAbs = requestedCont - sleepDelta;
    if (targetAbs <= q.nowAbs || targetAbs - q.nowAbs <= q.periodAbs / 2 || targetAbs - q.nowAbs > q.horizonAbs)
        return PresentVerdict::Due;
    const uint64_t acceptedAbs = q.acceptedCont > sleepDelta ? (q.acceptedCont - sleepDelta) : 0;
    const uint64_t span = q.periodAbs + (q.phasedOrdinary ? q.periodAbs / 2 : q.periodAbs / 16);
    const bool singleFrame = acceptedAbs != 0 && (targetAbs <= acceptedAbs || (targetAbs - acceptedAbs) <= span);

    const uint64_t anchor = q.anchorAbs > q.nowAbs ? q.nowAbs : q.anchorAbs;
    const uint64_t elapsed = anchor ? (q.nowAbs - anchor) : 0;
    const uint64_t age = elapsed / q.periodAbs;
    if (!anchor || age >= (q.calibrated ? kMaxPhaseAgePeriods : kUncalibratedMaxPhaseAgePeriods))
        return singleFrame ? PresentVerdict::DueUnphased : PresentVerdict::HoldForPhase;

    uint64_t nextEdge = anchor + q.periodAbs;
    if (age > 0) {
        const uint64_t grid = anchor + ((elapsed + q.periodAbs / 2) / q.periodAbs) * q.periodAbs;
        const uint64_t gap = grid > q.nowAbs ? (grid - q.nowAbs) : (q.nowAbs - grid);
        const uint64_t drift = age * (q.calibrated ? (q.periodAbs / 4096) : (q.periodAbs / 512));
        if (gap <= drift)
            return singleFrame ? PresentVerdict::DueUnphased : PresentVerdict::HoldForPhase;
        nextEdge = grid > q.nowAbs ? grid : (grid + q.periodAbs);
    }
    if (targetAbs <= nextEdge || targetAbs - nextEdge <= q.periodAbs / 2)
        return PresentVerdict::Due;
    if (q.antiLatchup && !q.phasedOrdinary && age <= 2 &&
        targetAbs > nextEdge + (q.periodAbs * 3) / 4 &&
        targetAbs < nextEdge + q.periodAbs - q.periodAbs / 16)
        return PresentVerdict::EscapeLatchup;
    return (singleFrame && q.phasedOrdinary) ? PresentVerdict::Due : PresentVerdict::HoldUntilEdge;
}

static constexpr int kLagEarliest = -2;
static constexpr unsigned kLagBins = 7;
static constexpr unsigned kLagUnknownBin = kLagBins;

constexpr unsigned lagBin(uint64_t requested, uint64_t shownAt, uint64_t period)
{
    if (!requested || !period)
        return kLagUnknownBin;
    const uint64_t half = period / 2;
    const uint64_t maxTracked = static_cast<uint64_t>(kLagBins) * period;
    int64_t periods = 0;
    if (shownAt >= requested) {
        const uint64_t late = shownAt - requested;
        if (late >= maxTracked)
            return kLagBins - 1;
        periods = static_cast<int64_t>((late + half) / period);
    } else {
        const uint64_t early = requested - shownAt;
        if (early >= maxTracked)
            return 0;
        periods = -static_cast<int64_t>((early + half) / period);
    }
    int64_t bin = periods - kLagEarliest;
    if (bin < 0)
        bin = 0;
    if (bin >= static_cast<int64_t>(kLagBins))
        bin = kLagBins - 1;
    return static_cast<unsigned>(bin);
}

// Pack swap_wait(swapID, options) results and kLastCompletedSwap into two 32-bit trace fields.
constexpr uint32_t packSwapWaitB(int32_t familyResult, int32_t ourResult)
{
    return (static_cast<uint32_t>(familyResult) & 0xffffu) |
           ((static_cast<uint32_t>(ourResult) & 0xffffu) << 16);
}

constexpr uint32_t packSwapWaitC(uint32_t lastCompleted, uint32_t options)
{
    return (lastCompleted & 0x00ffffffu) | ((options & 0x7fu) << 24) | (options & 0x80000000u);
}

// Default native-gop-display-status logging policy: 0 (off) avoids per-frame fCopyLock wait-log
// contention and 10 s GOPSTATUS bursts into pstore-console / UFS NVRAM log flushes (C4).
constexpr uint32_t kDefaultStatusLog = 0u;

// Default VRR minimum refresh rate: 0 (fixed rate, matching erhai fixedAttributes(120)) when
// piano-dpu-idle-refresh=0; 60 Hz when ProMotion 120<->60 idle refresh (mode 1) is active so
// CoreAnimation's ProMotion range matches the verified VFP-only 60/120 Hz panel timings;
// 30 Hz only when mode 2 (120<->60<->30) is explicitly requested.
constexpr uint32_t defaultVrrMinHz(bool external, uint32_t idleRefresh)
{
    if (external || idleRefresh == 0u)
        return 0u;
    return idleRefresh >= 2u ? 30u : 60u;
}

// The timing elements list the preferred mode first; WindowServer starts a display it has no choice for in the one that scores highest.
constexpr uint32_t timingScore(uint32_t count, uint32_t place) { return 1000u + count - place; }

// System Settings refresh-rate picker table for Xiaomi Pad 7 Pro (muyu, SM8635 CSOT O81).
// Default publishes 2 TimingElements: 120 Hz (index 0, highest score / default) and 60 Hz.
// Both share rate group 0 (timing@120, pure VFP switch, zero DCS writes) and are live-verified.
// 90 Hz is removed from the default picker (CSOT O81 NT36532E blanked on video-mode DCS rate-group
// switch in Z62c/Z62d); 144 Hz stays gated behind opt-in native-gop-display-144=1.
constexpr uint32_t kMaxPickerModes = 4u;
constexpr uint32_t kDefaultPickerHz[2] = {120u, 60u};
constexpr uint32_t kHighPickerHz = 144u;
constexpr uint32_t kDefaultTimingBaseID = 1000u;

struct PanelModeTable {
    uint32_t hz[kMaxPickerModes] = {};
    uint32_t count = 0;
    uint32_t defaultIndex = 0;

    constexpr uint32_t timingId(uint32_t index, uint32_t baseId = kDefaultTimingBaseID) const { return baseId + index; }
    constexpr uint32_t score(uint32_t index) const { return index < count ? timingScore(count, index) : 0u; }
    constexpr int findHz(uint32_t targetHz) const
    {
        for (uint32_t i = 0; i < count; ++i)
            if (hz[i] == targetHz)
                return static_cast<int>(i);
        return -1;
    }
    constexpr int findTimingId(uint32_t id, uint32_t baseId = kDefaultTimingBaseID) const
    {
        if (id < baseId)
            return -1;
        const uint32_t idx = id - baseId;
        return idx < count ? static_cast<int>(idx) : -1;
    }
};

constexpr PanelModeTable buildPanelModeTable(bool multiMode, uint32_t activeHz, bool allow144)
{
    PanelModeTable t{};
    if (!multiMode) {
        t.hz[0] = activeHz ? activeHz : 60u;
        t.count = 1u;
        t.defaultIndex = 0u;
        return t;
    }
    for (uint32_t i = 0; i < 2u; ++i)
        t.hz[i] = kDefaultPickerHz[i];
    t.count = 2u;
    if (allow144) {
        t.hz[2] = kHighPickerHz;
        t.count = 3u;
    }
    const int activeIdx = t.findHz(activeHz);
    t.defaultIndex = activeIdx >= 0 ? static_cast<uint32_t>(activeIdx) : 0u;
    return t;
}

enum class ModeSwitchAction : uint8_t {
    NoOp = 0,
    Invalid = 1,
    CallDpu = 2,
};

constexpr ModeSwitchAction planModeSwitch(const PanelModeTable &table, uint32_t currentTimingId,
                                          uint32_t requestedTimingId, uint32_t *targetHzOut = nullptr,
                                          uint32_t baseId = kDefaultTimingBaseID)
{
    const int idx = table.findTimingId(requestedTimingId, baseId);
    if (idx < 0)
        return ModeSwitchAction::Invalid;
    if (targetHzOut)
        *targetHzOut = table.hz[idx];
    return requestedTimingId == currentTimingId ? ModeSwitchAction::NoOp : ModeSwitchAction::CallDpu;
}

struct ModeSwitchOutcome {
    bool commit = false;
    bool syncActual = false;
    uint32_t finalHz = 0;
    uint32_t finalTimingId = 0;
    int32_t returnCode = 0;
};

// Interpret "PianoDpuMode"(targetHz, &verifiedHz) reply so NativeGopDisplay never publishes
// an unverified rate or diverges from live DPU scanout timing.
constexpr ModeSwitchOutcome classifyModeSwitchReply(const PanelModeTable &table, uint32_t currentHz,
                                                    uint32_t currentTimingId, uint32_t targetHz,
                                                    uint32_t targetTimingId, int32_t status,
                                                    uint32_t verifiedHz,
                                                    int32_t ioSuccess = 0,
                                                    int32_t ioAborted = static_cast<int32_t>(0xe00002ebu),
                                                    int32_t ioUnsupported = static_cast<int32_t>(0xe00002c7u),
                                                    int32_t ioIoError = static_cast<int32_t>(0xe00002cau),
                                                    uint32_t baseId = kDefaultTimingBaseID)
{
    ModeSwitchOutcome out{};
    out.finalHz = currentHz;
    out.finalTimingId = currentTimingId;
    out.returnCode = status;
    if (status == ioSuccess) {
        if (!verifiedHz) {
            out.returnCode = ioIoError;
            return out;
        }
        if (verifiedHz == targetHz) {
            out.commit = true;
            out.finalHz = targetHz;
            out.finalTimingId = targetTimingId;
            out.returnCode = ioSuccess;
            return out;
        }
        const int actualIdx = table.findHz(verifiedHz);
        if (actualIdx >= 0 && verifiedHz != currentHz) {
            out.syncActual = true;
            out.finalHz = verifiedHz;
            out.finalTimingId = table.timingId(static_cast<uint32_t>(actualIdx), baseId);
        }
        out.returnCode = ioUnsupported;
        return out;
    }
    if (status == ioAborted && verifiedHz && verifiedHz != currentHz) {
        const int actualIdx = table.findHz(verifiedHz);
        if (actualIdx >= 0) {
            out.syncActual = true;
            out.finalHz = verifiedHz;
            out.finalTimingId = table.timingId(static_cast<uint32_t>(actualIdx), baseId);
        }
    }
    return out;
}

// IOMobileFramebufferGetDigitalOutMode's block: the color and timing element a display runs in.
// With several timing elements WindowServer queries it on wake, and falls back to the highest score without an answer.
constexpr unsigned kModeBlock = 0x41u;
struct ModeBlock {
    uint32_t zero, colorID, timingID, rest[8];
};
static_assert(sizeof(ModeBlock) == 44, "the size WindowServer asks for");

}   // namespace goprefresh
