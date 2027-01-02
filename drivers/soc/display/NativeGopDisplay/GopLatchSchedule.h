// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adaptive 2-stage PLL-aware VBlank latch scheduling & PR #30 (94af491449) HW VBlank fixes.
// Adapted from UniXNU/GopFramebuffer NativeLatchSchedule.h + PR #30 (BSD-2-Clause-Patent) for
// NativeGopDisplay's mach-absolute-time VSync grid and PianoDpu INTF1 hardware VBlank IRQ.
//
// Portable (no kernel headers): host-tested in drivers/soc/display/NativeGopDisplay/tests/gop_host.cpp.
//
// Key PR #30 (94af491449) invariants preserved here:
//   1. hwVblankTick() clears latchCoarseWake = false AFTER cancelling latchTimer and BEFORE
//      invoking latchTick(), so genuine HW RD_PTR/INTF1 VBlank IRQs lock vsyncPllAnchor cleanly
//      without false CoarseOvershoot resets, while any chained next flip kicked synchronously
//      inside latchTick() retains its newly armed latchCoarseWake == true.
//   2. armVblankBeforeCounter() arms hardware VBlank BEFORE sampling frameCounter(), preventing
//      stale/zero counter reads after a short idle disarm window, and disarms cleanly on flip
//      failure when no VSync client or latch request remains active.
#pragma once
#include <stdint.h>

namespace goplatch {

struct Config {
    bool pllEnabled = true;
    bool twoStageEnabled = true;
    uint64_t vsyncInterval = 0;  // frame period in mach absolute units
    uint64_t leadAbs = 0;        // Stage-1 lead before predicted VBlank (e.g. 300 us)
    uint64_t pollAbs = 0;        // Stage-2 fine poll interval (e.g. 150 us)
};

enum class Mode : uint8_t {
    LegacyTimeout500US,  // !pllEnabled: 500 us fallback timer
    CoarseWakeAt,        // Stage 1: single wake to (next VBlank - leadAbs)
    FineWakeAt,          // Stage 2: 150 us fine wake
    FineTimeout150US,    // Stage 2 fallback when pollAbs == 0
};

struct Plan {
    Mode mode = Mode::LegacyTimeout500US;
    uint64_t deadline = 0;
    bool coarseWake = false;
};

constexpr Plan planArm(const Config &cfg, uint64_t vsyncPllAnchor, uint64_t now, bool initial)
{
    if (!cfg.pllEnabled)
        return {Mode::LegacyTimeout500US, 0, false};

    // Stage 1 (coarse sleep): ONLY on initial flip when PLL anchor is fresh (<= 16 frames old)
    // and predicted next VBLANK is more than (lead + poll) away.
    if (initial && cfg.twoStageEnabled && cfg.vsyncInterval && cfg.leadAbs && cfg.pollAbs &&
        vsyncPllAnchor && now >= vsyncPllAnchor &&
        cfg.vsyncInterval <= UINT64_MAX / 16ull &&
        (now - vsyncPllAnchor) <= cfg.vsyncInterval * 16ull &&
        cfg.leadAbs <= UINT64_MAX - cfg.pollAbs) {
        const uint64_t phase = (now - vsyncPllAnchor) % cfg.vsyncInterval;
        const uint64_t rem = cfg.vsyncInterval - phase;
        const uint64_t minCoarse = cfg.leadAbs + cfg.pollAbs;
        if (rem > minCoarse && rem < cfg.vsyncInterval) {
            uint64_t sleepAbs = rem - cfg.leadAbs;
            const uint64_t maxSleep = cfg.vsyncInterval > cfg.leadAbs ? cfg.vsyncInterval - cfg.leadAbs : cfg.pollAbs;
            if (sleepAbs > maxSleep)
                sleepAbs = maxSleep;
            if (sleepAbs > cfg.pollAbs && sleepAbs <= UINT64_MAX - now)
                return {Mode::CoarseWakeAt, now + sleepAbs, true};
        }
    }

    if (cfg.pollAbs && cfg.pollAbs <= UINT64_MAX - now)
        return {Mode::FineWakeAt, now + cfg.pollAbs, false};
    return {Mode::FineTimeout150US, 0, false};
}

enum class LatchOutcome : uint8_t {
    NoChange,         // !pllEnabled || pending || late
    AnchorLocked,     // Stage 2 fine poll or genuine HW VBlank confirmed true VBlank edge
    CoarseOvershoot,  // Stage 1 timer-only coarse wake overshot VBlank: reset anchor for 1-frame self-heal
};

// Called on latch completion (when !(pending && !late)). Always clears latchCoarseWake = false.
inline LatchOutcome finishLatch(bool pllEnabled, bool pending, bool late, uint64_t latchNow,
                                uint64_t &vsyncPllAnchor, bool &latchCoarseWake)
{
    LatchOutcome outcome = LatchOutcome::NoChange;
    if (pllEnabled && !pending && !late) {
        if (!latchCoarseWake) {
            vsyncPllAnchor = latchNow;
            outcome = LatchOutcome::AnchorLocked;
        } else {
            vsyncPllAnchor = 0;
            outcome = LatchOutcome::CoarseOvershoot;
        }
    }
    latchCoarseWake = false;
    return outcome;
}

struct FrameCounterSample {
    bool hasCounter = false;
    uint32_t startCounter = 0;
    bool armedVblank = false;
};

// PR #30 (94af491449) Bug #2: arm HW VBlank BEFORE sampling frameCounter() so waking from a short
// idle gap (< 33.3 ms after disarm) never reads a stale/zero counter.
template <class ArmVblankFn, class ReadCounterFn>
inline FrameCounterSample sampleFrameCounterArmed(bool canArmVblank, ArmVblankFn armVblank,
                                                  ReadCounterFn readCounter)
{
    FrameCounterSample out{};
    if (canArmVblank) {
        armVblank(true);
        out.armedVblank = true;
    }
    const uint32_t fc = readCounter();
    if (fc != 0u) {
        out.startCounter = fc;
        out.hasCounter = true;
    }
    return out;
}

// Cleanup helper when a flip fails after sampleFrameCounterArmed(): clears pending counter state
// and disarms VBlank only when no VSync clients or in-flight latch request still need it.
template <class ArmVblankFn>
inline void cleanupFailedFlipVblank(FrameCounterSample &sample, bool vsyncWanted, bool hasLatchRequest,
                                    ArmVblankFn armVblank)
{
    sample.hasCounter = false;
    sample.startCounter = 0;
    if (sample.armedVblank) {
        sample.armedVblank = false;
        if (!vsyncWanted && !hasLatchRequest)
            armVblank(false);
    }
}

struct LatchTracker {
    uint64_t vsyncPllAnchor = 0;
    bool latchCoarseWake = false;
    bool pendingHasCounter = false;
    uint32_t pendingStartCounter = 0;
    uint64_t coarseSleeps = 0;
    uint64_t finePolls = 0;
    uint64_t coarseOvershoots = 0;
    uint64_t hwVblankLatches = 0;

    void reset()
    {
        vsyncPllAnchor = 0;
        latchCoarseWake = false;
        pendingHasCounter = false;
        pendingStartCounter = 0;
    }

    Plan arm(const Config &cfg, uint64_t nowAbs, bool initial)
    {
        const Plan p = planArm(cfg, vsyncPllAnchor, nowAbs, initial);
        latchCoarseWake = p.coarseWake;
        if (p.mode == Mode::CoarseWakeAt)
            ++coarseSleeps;
        else if (p.mode == Mode::FineWakeAt || p.mode == Mode::FineTimeout150US)
            ++finePolls;
        return p;
    }

    LatchOutcome complete(bool pllEnabled, bool pending, bool late, uint64_t latchNow)
    {
        const LatchOutcome o = finishLatch(pllEnabled, pending, late, latchNow, vsyncPllAnchor, latchCoarseWake);
        if (o == LatchOutcome::CoarseOvershoot)
            ++coarseOvershoots;
        return o;
    }

    // PR #30 (94af491449) Bug #1: update vsyncPllAnchor on real HW VBlank, cancel latchTimer,
    // clear latchCoarseWake = false BEFORE calling latchTick() so genuine HW VBlank completions
    // never misclassify as CoarseOvershoot AND chained flips kicked inside latchTick() retain
    // their newly armed latchCoarseWake == true.
    template <class CancelTimerFn, class LatchTickFn>
    void onHwVblankTick(bool pllEnabled, uint64_t hwNowAbs, bool hasLatchRequest,
                        CancelTimerFn cancelTimer, LatchTickFn latchTick)
    {
        if (pllEnabled && hwNowAbs)
            vsyncPllAnchor = hwNowAbs;
        if (hasLatchRequest) {
            cancelTimer();
            latchCoarseWake = false;
            ++hwVblankLatches;
            latchTick();
        }
    }
};

}  // namespace goplatch
