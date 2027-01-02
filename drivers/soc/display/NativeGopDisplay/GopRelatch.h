/* SPDX-License-Identifier: MIT */
/* Pre-row-0 late GPU fence relatch state machine for NativeGopDisplay.
 * Adapted cleanly from Snapintosh/SnapAdreno src/AdrenoDisplayRelatch.h (a2d43d0, MIT) to
 * NativeGopDisplay's mach-absolute-time VSync grid and per-surface GPU fence polling.
 *
 * Portable (no kernel headers): tested by drivers/soc/display/NativeGopDisplay/tests/gop_host.cpp.
 *
 * Why: when a swap at the queue head still has a pending GPU writer at the VSync latch, deferring it
 * to the next VSync costs a full refresh period (8.33 ms at 120 Hz -> 60 Hz drop). As long as the
 * GPU finishes BEFORE the pre-row-0 deadline (`row0Abs - effectiveGuard()`), the relatch timer
 * wakes every `pollAbs` (default 200 us) and presents the frame into the current refresh window.
 * Once `now >= deadlineAbs`, `open` drops to false so the copy/flip never overtakes row 0. */
#pragma once
#include <stdint.h>
#include <string.h>

namespace goprelatch {

static constexpr unsigned kBins = 8u; /* <1 <2 <3 <4 <6 <9 <17 ms, and >= next latch */
static constexpr uint32_t kCleanDecayStreak = 16u;

enum class Mode : uint8_t {
    Off = 0,
    Active = 1,      /* relatch and present before row-0 deadline */
    MeasureOnly = 2, /* record release-time histogram without relatching */
};

/* Resolve effective relatch mode from boot-arg and display pipeline mode.
 *   bootArg 0 -> Off
 *   bootArg 1 (default) -> Active in CPU-copy mode only; Off in B1b flip mode
 *                          (double-buffered CTL_FLUSH never races beam row 0)
 *   bootArg 2 -> explicit opt-in: Active in legacy B1b flip mode (Off when gpuFrameActive),
 *                MeasureOnly in CPU-copy mode.
 * External displays, disabled surface-sync, and TurnipMetal GpuFrame mode always force Off. */
constexpr Mode resolveMode(uint32_t bootArg, bool flipMode, bool external, bool surfaceSync,
                           bool gpuFrameActive = false) {
    if (external || !surfaceSync || gpuFrameActive || bootArg == 0u || bootArg > 2u)
        return Mode::Off;
    if (flipMode)
        return bootArg == 2u ? Mode::Active : Mode::Off;
    return bootArg == 2u ? Mode::MeasureOnly : Mode::Active;
}

enum class Outcome : uint8_t {
    Wait = 0, /* still busy; re-arm timer */
    Go = 1,   /* GPU released before deadline and mode == Active; present now */
    Done = 2, /* released after deadline or measure-only; end relatch */
    Gone = 3, /* queue head changed or not pending; cancel */
};

struct Relatch {
    Mode mode = Mode::Off;
    uint64_t pollAbs = 1;
    uint64_t baseGuardAbs = 0;
    uint64_t maxGuardAbs = 0;
    uint64_t slackAbs = 0;
    uint64_t msAbs = 1;
    uint32_t cleanStreak = 0;

    /* Pending relatch state (RL3: head compared by identity only, never dereferenced here). */
    bool pending = false;
    bool open = false;
    const void *head = nullptr;
    uint32_t headId = 0;
    uint64_t row0Abs = 0;
    uint64_t deadlineAbs = 0;
    uint64_t sinceAbs = 0;
    uint64_t releasedAbs = 0;

    /* Current telemetry window counters. */
    uint64_t armed = 0;
    uint64_t go = 0;
    uint64_t late = 0;
    uint64_t gone = 0;
    uint64_t gated = 0;
    uint64_t polls = 0;
    uint64_t ovt = 0;
    uint64_t leadCount = 0;
    uint64_t leadSum = 0;
    uint64_t leadMin = 0;
    uint64_t waitSum = 0;
    uint64_t hist[kBins]{};

    /* Lifetime totals across windows (monotonic). */
    uint64_t totalArmed = 0;
    uint64_t totalGo = 0;
    uint64_t totalLate = 0;
    uint64_t totalGone = 0;
    uint64_t totalOvt = 0;

    void init(Mode m, uint64_t poll, uint64_t baseGuard, uint64_t maxGuard, uint64_t oneMs) {
        memset(this, 0, sizeof(*this));
        mode = m;
        pollAbs = poll ? poll : 1u;
        baseGuardAbs = baseGuard;
        maxGuardAbs = maxGuard >= baseGuard ? maxGuard : baseGuard;
        slackAbs = 0;
        msAbs = oneMs ? oneMs : 1u;
    }

    uint64_t effectiveGuard() const {
        const uint64_t sum = baseGuardAbs + slackAbs;
        return (sum < baseGuardAbs || sum > maxGuardAbs) ? maxGuardAbs : sum;
    }

    uint64_t deadlineFor(uint64_t row0) const {
        const uint64_t g = effectiveGuard();
        return row0 > g ? (row0 - g) : 0u;
    }

    bool canArm(uint64_t nowAbs, uint64_t row0) const {
        if (mode == Mode::Off || !row0 || row0 <= nowAbs) return false;
        return nowAbs < deadlineFor(row0);
    }

    void arm(const void *h, uint32_t id, uint64_t row0, uint64_t nowAbs) {
        pending = true;
        open = true;
        head = h;
        headId = id;
        row0Abs = row0;
        deadlineAbs = deadlineFor(row0);
        sinceAbs = nowAbs;
        releasedAbs = 0;
        ++armed;
        ++totalArmed;
    }

    unsigned binOf(uint64_t dt) const {
        static constexpr uint8_t kEdgeMs[kBins - 1] = {1u, 2u, 3u, 4u, 6u, 9u, 17u};
        for (unsigned i = 0u; i < kBins - 1u; ++i) {
            if (dt < uint64_t(kEdgeMs[i]) * msAbs) return i;
        }
        return kBins - 1u;
    }

    /* Poll at nowAbs: head identity (pointer + swap ID), whether GPU writers are still active. */
    Outcome check(const void *h, uint32_t id, bool writersBusy, uint64_t nowAbs) {
        if (!pending) return Outcome::Gone;
        if (h != head || id != headId) {
            ++gone;
            ++totalGone;
            pending = false;
            return Outcome::Gone;
        }
        ++polls;
        if (open && nowAbs >= deadlineAbs) {
            open = false;
            if (writersBusy || !releasedAbs) {
                ++late;
                ++totalLate;
            }
        }
        if (writersBusy) return Outcome::Wait;
        if (!releasedAbs) {
            releasedAbs = nowAbs > sinceAbs ? nowAbs : (sinceAbs + 1u);
            ++hist[binOf(releasedAbs - sinceAbs)];
        }
        if (open && mode == Mode::Active) return Outcome::Go;
        pending = false;
        return Outcome::Done;
    }

    uint64_t nextPollAbs(uint64_t nowAbs) const {
        const uint64_t next = nowAbs + pollAbs;
        if (open && deadlineAbs > nowAbs && next > deadlineAbs) return deadlineAbs;
        return next;
    }

    void gatedOut() { ++gated; }

    /* Complete a GO attempt: took (whether head was latched into row0Abs's frame), startAbs (time
     * present began), overtook (whether copy/flip ran past row0Abs). Adapts slackAbs (L1/L2). */
    void copied(bool took, uint64_t startAbs, bool overtook) {
        pending = false;
        if (!took) {
            ++gone;
            ++totalGone;
            return;
        }
        ++go;
        ++totalGo;
        const uint64_t wait = startAbs > sinceAbs ? (startAbs - sinceAbs) : 0u;
        const uint64_t lead = row0Abs > startAbs ? (row0Abs - startAbs) : 0u;
        waitSum += wait;
        ++leadCount;
        leadSum += lead;
        if (!leadMin || lead < leadMin) leadMin = lead;
        if (overtook) {
            ++ovt;
            ++totalOvt;
            cleanStreak = 0u;
            const uint64_t maxSlack = maxGuardAbs > baseGuardAbs ? (maxGuardAbs - baseGuardAbs) : 0u;
            const uint64_t step = slackAbs ? slackAbs : (baseGuardAbs ? baseGuardAbs / 2u : pollAbs);
            slackAbs = (slackAbs + step > maxSlack) ? maxSlack : (slackAbs + step);
        } else if (slackAbs > 0u) {
            if (++cleanStreak >= kCleanDecayStreak) {
                cleanStreak = 0u;
                slackAbs /= 2u;
            }
        }
    }

    /* Next VSync tick (RL3/RL4): bin an unreleased head as "not before the next latch" and end. */
    void onTick() {
        if (!pending) return;
        if (!releasedAbs) {
            ++hist[kBins - 1u];
            if (open) {
                ++late;
                ++totalLate;
            }
        }
        pending = false;
    }

    void cancel() { pending = false; }

    void nextWindow() {
        armed = go = late = gone = gated = polls = ovt = 0;
        leadCount = leadSum = leadMin = waitSum = 0;
        memset(hist, 0, sizeof(hist));
    }
};

} /* namespace goprelatch */
