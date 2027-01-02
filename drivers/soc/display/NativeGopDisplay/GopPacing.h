// SPDX-License-Identifier: BSD-2-Clause-Patent
// Portions informed by Snapdragon-Hackintosh X1EDisplayPacing.h (MIT) & X1EGopDisplay.cpp (BSD-2-Clause-Patent),
// and Snapdragon8Elite-Hackintosh drivers/NativeGopDisplay/GopPacing.h (v0.7.6.1).
// Clean-room host-testable VBL period clamp, mHz calculation, note_vbl_ISR standby/teardown guard,
// dynamic refresh rate validation (muyu {60, 120} + opt-in 144 Hz), and async thread_call refresh
// state machine for NativeGopDisplay.
#pragma once
#include <stdint.h>

namespace goppacing {

// Clamp a measured VBL period to within +/-2% of the nominal period for nominalHz (30..240 Hz,
// fallback 60 Hz). Out-of-range or zero measurements fall back to the nominal period in ns.
inline uint32_t clampedVblPeriodNs(uint64_t measuredNs, uint32_t nominalHz)
{
    const uint32_t hz = (nominalHz >= 30u && nominalHz <= 240u) ? nominalHz : 60u;
    const uint32_t nomNs = (1000000000u + hz / 2u) / hz;
    if (measuredNs == 0ULL)
        return nomNs;
    const uint64_t tol = static_cast<uint64_t>(nomNs) / 50u;   // +/- 2%
    if (measuredNs + tol < nomNs || measuredNs > static_cast<uint64_t>(nomNs) + tol)
        return nomNs;
    return static_cast<uint32_t>(measuredNs);
}

inline uint64_t absToContinuous(uint64_t absTs, uint64_t nowAbs, uint64_t nowCont)
{
    if (!absTs)
        return 0ULL;
    if (nowCont <= nowAbs)
        return absTs;
    const uint64_t asleep = nowCont - nowAbs;
    return (absTs > UINT64_MAX - asleep) ? UINT64_MAX : (absTs + asleep);
}

inline uint32_t computeMilliHz(uint32_t dFrames, uint64_t dNs)
{
    if (!dFrames || !dNs)
        return 0u;
    const uint64_t mhz = (static_cast<uint64_t>(dFrames) * 1000000000000ULL + dNs / 2ULL) / dNs;
    return mhz > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(mhz);
}

// Guard iomfbNoteVBL so standby idle / dark VBL disarm and stop teardown are never disrupted.
constexpr bool shouldEmitNoteVbl(bool noteVblEnabled, bool displayOn, bool powerPublishedOff,
                                 bool vblStopped, bool vblIdle, bool stopping)
{
    return noteVblEnabled && displayOn && !powerPublishedOff && !vblStopped && !vblIdle && !stopping;
}

// Dynamic refresh rates allowed on muyu: {60, 120} Hz (pure VFP, zero DCS writes) by default,
// plus 144 Hz when explicitly opted in via native-gop-display-144=1.
constexpr bool isDynamicVfpHz(uint32_t hz, bool allow144 = false)
{
    return hz == 120u || hz == 60u || (allow144 && hz == 144u);
}

// Coalesced non-blocking async state machine for runtime {120, 60} (+ opt-in 144) Hz transitions
// off the IOMFB WorkLoop.
struct AsyncRefreshState {
    uint32_t activeHz = 0;
    uint32_t pendingHz = 0;
    bool enabled = false;
    bool allow144 = false;
    bool inFlight = false;
    bool locked = false;
    bool stopping = false;
    uint32_t requests = 0;
    uint32_t coalesced = 0;
    uint32_t completed = 0;
    uint32_t failures = 0;

    void init(uint32_t initialHz, bool dynEnabled, bool lockedAtBoot, bool allow144OptIn = false)
    {
        activeHz = initialHz;
        pendingHz = 0;
        enabled = dynEnabled;
        allow144 = allow144OptIn;
        inFlight = false;
        locked = lockedAtBoot;
        stopping = false;
        requests = coalesced = completed = failures = 0;
    }

    enum class EnqueueResult : uint8_t {
        Queued = 0,
        Coalesced,
        AlreadyActive,
        InvalidRate,
        Unsupported,
        Locked,
        Stopping,
    };

    EnqueueResult request(uint32_t targetHz, bool &shouldKick)
    {
        shouldKick = false;
        if (stopping)
            return EnqueueResult::Stopping;
        if (!enabled)
            return EnqueueResult::Unsupported;
        if (!isDynamicVfpHz(targetHz, allow144))
            return EnqueueResult::InvalidRate;
        if (locked)
            return EnqueueResult::Locked;
        if (!inFlight && pendingHz == 0 && activeHz == targetHz)
            return EnqueueResult::AlreadyActive;
        ++requests;
        if (inFlight) {
            if (pendingHz != 0)
                ++coalesced;
            pendingHz = targetHz;
            return EnqueueResult::Coalesced;
        }
        pendingHz = targetHz;
        shouldKick = true;
        return EnqueueResult::Queued;
    }

    bool beginNext(uint32_t &outHz)
    {
        if (stopping || locked || !pendingHz) {
            pendingHz = 0;
            inFlight = false;
            return false;
        }
        if (pendingHz == activeHz) {
            pendingHz = 0;
            inFlight = false;
            return false;
        }
        outHz = pendingHz;
        pendingHz = 0;
        inFlight = true;
        return true;
    }

    bool finishStep(uint32_t verifiedHz, bool ok, bool lockedOut, bool &morePending)
    {
        inFlight = false;
        if (ok && isDynamicVfpHz(verifiedHz, allow144)) {
            activeHz = verifiedHz;
            ++completed;
        } else {
            ++failures;
            if (isDynamicVfpHz(verifiedHz, allow144))
                activeHz = verifiedHz;
            if (lockedOut) {
                locked = true;
                pendingHz = 0;
            }
        }
        morePending = !stopping && !locked && pendingHz != 0 && pendingHz != activeHz;
        if (!morePending && (stopping || locked || pendingHz == activeHz))
            pendingHz = 0;
        return morePending;
    }

    void beginStop()
    {
        stopping = true;
        pendingHz = 0;
    }
};

}   // namespace goppacing
