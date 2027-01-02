// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gopcompose {

// Enable NativeGopDisplay -> PianoDpuPanel routing for both level 1 (light) and level 2 (full cold).
constexpr bool dpuPanelEnabled(unsigned bootArg, bool external)
{
    return !external && (bootArg == 1u || bootArg == 2u);
}

// Per display, protected by the copy lock. A new ON after exhaustion
// starts a fresh budget. Repeated ON during backoff cannot reset it.
struct PanelRetry {
    uint64_t due = 0;
    unsigned attempts = 0;
    bool exhausted = false;

    bool schedule(uint64_t now, uint64_t delay)
    {
        if (attempts >= 5) {
            due = 0;
            exhausted = true;
            return false;
        }
        ++attempts;
        due = now + delay;
        return true;
    }
};

// Fail-safe wake policy: only report panel awake (allowing backlightCallout(true))
// when PianoDpuPanel(on=true) succeeded (!needsWake && live). On kIOReturnBusy or
// failed cold wake (kIOReturnIOError / gAsleep=true), keep needsWake=true, keep
// backlight OFF, and retry with bounded delay.
inline bool shouldFinishPanelWake(bool on, bool wakeConfirmed, bool needsWake)
{
    return !on || (wakeConfirmed && !needsWake);
}

// Tracks "piano-display-power" publication on the work loop. Early boot off
// states before the panel has ever been commanded on (or published on) are
// suppressed so consumers do not suspend or park before kAPIPowerState becomes 1.
struct DisplayPowerPublishState {
    bool published = false;
    bool publishedOn = false;
    bool seenOn = false;
    bool suppressedLogged = false;
    uint32_t suppressedSystem = 0;
    uint32_t suppressedAPI = 0;

    void noteOn() { seenOn = true; }

    bool allowPublish(bool on, uint32_t system, uint32_t api, bool *shouldLog = nullptr)
    {
        if (shouldLog)
            *shouldLog = false;
        if (on) {
            seenOn = true;
            return true;
        }
        if (seenOn || publishedOn)
            return true;
        if (!suppressedLogged || suppressedSystem != system || suppressedAPI != api) {
            suppressedLogged = true;
            suppressedSystem = system;
            suppressedAPI = api;
            if (shouldLog)
                *shouldLog = true;
        }
        return false;
    }

    // Returns true when clients should be notified of a property change.
    bool recordPublish(bool on)
    {
        if (on)
            seenOn = true;
        if (published && on == publishedOn)
            return false;
        published = true;
        publishedOn = on;
        return true;
    }

    bool isPublishedOff() const { return published && !publishedOn; }
};

// Used under the copy lock. A request can supersede the one in flight. Only the
// work loop publishes a completed wake, so a stale completion cannot light the panel.
struct PanelPower {
    bool wantedOn = true;
    bool pending = false;
    bool ready = true;
    bool wakeComplete = false;

    bool request(bool on, bool retryExhausted = false)
    {
        if (on == wantedOn)
            return on && retryExhausted && requeueWake();
        wantedOn = on;
        pending = true;
        wakeComplete = false;
        return true;
    }

    bool begin(bool &on)
    {
        if (!pending)
            return false;
        on = wantedOn;
        pending = false;
        ready = false;
        return true;
    }

    // Both a panel wake and a backlight-only wake release presentation.
    void finish(bool on)
    {
        ready = on;
        wakeComplete = ready && wantedOn && !pending;
    }

    bool requeueWake()
    {
        if (!wantedOn || pending || ready)
            return false;
        pending = true;
        wakeComplete = false;
        return true;
    }

    bool canPresent() const { return wantedOn && !pending && ready; }
};

// Post-wake first-latched-flip backlight gate (under fCopyLock).
// Holds backlightCallout(true) after panelWake() until the first post-wake
// frame latches (or finishes a full compose in non-flip mode), preventing a
// brief white flash on CSOT O81 wake while keeping a bounded timeout fallback
// so static screens with no new swaps can never stay permanently black.
struct WakeBacklightGate {
    static constexpr uint64_t kDefaultTimeoutNs = 200000000ull; // 200 ms

    enum class Reason : uint8_t {
        None = 0,
        LatchedFlip = 1,
        FullCompose = 2,
        Timeout = 3,
        Shutdown = 4,
    };

    bool armed = false;
    bool lightPending = false;
    Reason lastReason = Reason::None;
    uint64_t armedAbs = 0;
    uint64_t deadlineAbs = 0;

    static const char *reasonName(Reason r)
    {
        switch (r) {
        case Reason::LatchedFlip: return "latched-flip";
        case Reason::FullCompose: return "full-compose";
        case Reason::Timeout:     return "timeout";
        case Reason::Shutdown:    return "shutdown";
        default:                  return "none";
        }
    }

    // Arms on confirmed panel wake. Calling while already armed keeps the
    // earlier deadline so repeated wake notifications cannot postpone light.
    bool arm(uint64_t nowAbs, uint64_t timeoutAbs)
    {
        if (armed || !timeoutAbs)
            return false;
        armed = true;
        lightPending = false;
        lastReason = Reason::None;
        armedAbs = nowAbs;
        deadlineAbs = (UINT64_MAX - nowAbs < timeoutAbs) ? UINT64_MAX : (nowAbs + timeoutAbs);
        return true;
    }

    void cancel()
    {
        armed = false;
        lightPending = false;
        armedAbs = 0;
        deadlineAbs = 0;
    }

    bool shouldDeferBacklight() const { return armed || lightPending; }

    bool onFrameReady(bool latchedFlip, bool fullCompose)
    {
        if (!armed || (!latchedFlip && !fullCompose))
            return false;
        armed = false;
        lightPending = true;
        lastReason = latchedFlip ? Reason::LatchedFlip : Reason::FullCompose;
        deadlineAbs = 0;
        return true;
    }

    bool pollTimeout(uint64_t nowAbs)
    {
        if (!armed || nowAbs < deadlineAbs)
            return false;
        armed = false;
        lightPending = true;
        lastReason = Reason::Timeout;
        deadlineAbs = 0;
        return true;
    }

    bool onShutdown()
    {
        if (!armed)
            return false;
        armed = false;
        lightPending = true;
        lastReason = Reason::Shutdown;
        deadlineAbs = 0;
        return true;
    }

    // Consumes pending backlight enable on the work loop (or stopCopies).
    // If canLight is false (e.g. power-off raced in), clears pending without lighting.
    bool takePendingLight(bool canLight, Reason *outReason = nullptr, uint64_t *outArmedAbs = nullptr)
    {
        if (!lightPending)
            return false;
        lightPending = false;
        if (!canLight)
            return false;
        if (outReason)
            *outReason = lastReason;
        if (outArmedAbs)
            *outArmedAbs = armedAbs;
        return true;
    }
};

} // namespace gopcompose
