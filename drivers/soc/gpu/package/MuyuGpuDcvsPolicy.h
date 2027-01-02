// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++20 tiered Adreno 735 (SM8635 cliffs) GPU DCVS policy for GpuPowerProbe.
// Zero IOKit dependencies so ASan/UBSan host tests exercise the exact kernel governor logic.
#pragma once

#include <stdint.h>

namespace muyu_gpu_dcvs {

// Matching ShengGmuVotesSource.h SM8635 Adreno 735 11-level OPP table:
//   L1=255MHz (2.14GB/s), L2=353MHz (6.07GB/s), L6=736MHz (12.45GB/s),
//   L8=900MHz (16.50GB/s, ACV perfmode=8), L11=1100MHz (16.50GB/s).
static constexpr uint32_t kGpuMHz[12] = {
    0u, 255u, 353u, 500u, 633u, 684u, 736u, 835u, 900u, 950u, 1000u, 1100u,
};
static constexpr unsigned kTapBoostLevel = 6u;       // 736 MHz (12.45 GB/s, avoids ACV perfmode=8)
static constexpr unsigned kDragBoostLevel = 9u;      // 950 MHz (16.50 GB/s full DDR bandwidth)
static constexpr unsigned kDeadlineBoostLevel = 9u;  // 950 MHz (16.50 GB/s full DDR, avoids 1100 MHz turbo over-volt)
static constexpr unsigned kNominalTop = 9u;          // 950 MHz (16.50 GB/s full DDR, TURBO_L1 ACD 0xa8285ffd)
static constexpr uint64_t kUtilWindowNs = 12000000ull; // 12 ms minimum frame-scale utilization window
static constexpr uint64_t kTapHoldMaxNs = 350000000ull;       // 350 ms single-tap pulse
static constexpr uint64_t kDragTurboHoldNs = 250000000ull;    // 250 ms L11 turbo latch (independent of L9 dragHoldNs)
static constexpr uint64_t kTouchStreakGapNs = 250000000ull;   // <=250 ms between events builds drag streak
static constexpr uint64_t kWakeHoldNs = 150000000ull;         // 150 ms on idle->active resume
static constexpr uint64_t kIdleDropNs = 200000000ull;         // 200 ms idle before floor drop (prevents inter-frame IFPC thrashing)
static constexpr uint64_t kFrameHoldNs = 250000000ull;        // 250 ms active display frame-stream hold
static constexpr unsigned kFrameHoldLevel = 6u;               // 736 MHz (rail=0x100, 12.45 GB/s, avoids ACV perfmode=8)
static constexpr unsigned kTurboBusyPct = 70u;                // >=70% sustained busy to enter L10/L11 TURBO
static constexpr unsigned kTurboSpikePct = 75u;               // >75% single-window spike enters L10/L11 TURBO
static constexpr unsigned kTurboExitBusyPct = 40u;            // <=40% x4 windows steps L11/L10 back down to L9
static constexpr uint64_t kDeepIdleWaitNs = 1000000000ull;    // 1.0 s at floor before 250 ms poll
static constexpr uint64_t kActiveFloorHoldNs = 120000000ull;  // 120 ms active 3D/compute burst hold before idle decay
static constexpr unsigned kHotCpuActiveFloorBusyPct = 45u;    // >=45% GPU busy (or queueDepth >= 2) required for active floor when cpuStage >= 1

// Normalize `muyu-gpu-llcc` boot-arg into MuyuGpuLlcc.h v50 mode:
//   0 = disabled (rollback), 1 = full live-verified 6-slice SM8635 v50 init/activate (mode 3),
//   2 = read-only telemetry probe, 3 = full v50 init/activate, >3 = fail-closed disabled.
inline unsigned resolveLlccBootMode(unsigned rawMode) {
    if (rawMode == 1u) return 3u;
    if (rawMode <= 3u) return rawMode;
    return 0u;
}

// Resolve active-burst GPU floor OPP level (0 = disabled, 1..top = active floor):
//   - Explicit `muyu-gpu-active-floor`: 0 = off, 1 = top (L11 = 1100 MHz), 2..11 = min(val, top).
//   - When omitted: Performance profile (`muyu-thermal-performance=1`) -> top; Balanced/Battery -> 0.
inline unsigned resolveActiveFloorLevel(bool perfProfile, bool hasBootArg,
                                        uint32_t bootArgVal, unsigned topLevel) {
    const unsigned top = (topLevel >= 1u && topLevel <= 11u) ? topLevel : 11u;
    if (hasBootArg) {
        if (bootArgVal == 0u) return 0u;
        if (bootArgVal == 1u) return top;
        return bootArgVal <= top ? bootArgVal : top;
    }
    return perfProfile ? top : 0u;
}

// Multi-slot ceiling arbitration (referenced from PianoGpuCeiling):
// Slot 0 = thermal guard, Slot 1 = power profile / Energy Mode, Slot 2 = external/sweep, Slot 3 = spare.
static constexpr unsigned kCeilingSlotThermal = 0u;
static constexpr unsigned kCeilingSlotPowerMode = 1u;
static constexpr unsigned kCeilingSlotExternal = 2u;
static constexpr unsigned kCeilingSlotSpare = 3u;
static constexpr unsigned kCeilingSlotCount = 4u;

// Tri-state display-wake policy (referenced from UniXNU-sheng GpuDcvsPolicy.h):
//   0 = off (never boost from display swaps/deadlines alone)
//   1 = desktop-only (boost 120 Hz desktop/UI frames, suppress during sustained heavy 3D rendering)
//   2 = always (always honor display-wake / frame-hold boosts)
static constexpr unsigned kDisplayWakeOff = 0u;
static constexpr unsigned kDisplayWakeDesktop = 1u;
static constexpr unsigned kDisplayWakeAlways = 2u;

struct GpuCeilingSlots {
    unsigned slots[kCeilingSlotCount] = {};

    void set(unsigned slot, unsigned maxLevel) {
        if (slot < kCeilingSlotCount) slots[slot] = maxLevel;
    }
    void clear(unsigned slot) {
        if (slot < kCeilingSlotCount) slots[slot] = 0u;
    }
    unsigned effective(unsigned defaultTop) const {
        unsigned cap = defaultTop;
        for (unsigned i = 0u; i < kCeilingSlotCount; ++i) {
            const unsigned s = slots[i];
            if (s >= 1u && s < cap) cap = s;
        }
        return cap;
    }
};

inline unsigned thermalLimit(unsigned level, unsigned cap) {
    return cap && cap < level ? cap : level;
}

inline unsigned pollIntervalMs(bool active, bool shallowIdle, bool deepIdle, bool tracePerf) {
    if (tracePerf || active || !shallowIdle) return 16u;
    return deepIdle ? 250u : 100u;
}

static inline unsigned gpuLevelFor(uint64_t mhz, unsigned top) {
    unsigned l = 1u;
    while (l < top && kGpuMHz[l] < mhz) ++l;
    return l;
}

struct GpuDcvsSample {
    uint64_t nowNs = 0;
    uint64_t dtNs = 0;
    uint64_t busyNs = 0;
    bool ringBusy = false;
    uint32_t touchCount = 0;
    bool deadlineBoost = false;
    unsigned floor = 1u;
    unsigned top = 11u;
    unsigned thermalCapLevel = 0u; // 0 = uncapped (slot 0)
    uint64_t dragHoldNs = 600000000ull; // 0 = touch boost disabled
    bool frameActivity = false;
    unsigned powerCapLevel = 0u;   // 0 = uncapped (slot 1)
    unsigned extCapLevel = 0u;     // 0 = uncapped (slot 2)
    unsigned displayWakeMode = kDisplayWakeDesktop;
    bool activeGpuRender = false;
    unsigned frameHoldLevel = kFrameHoldLevel;
    unsigned turboBusyPct = kTurboBusyPct; // runtime default in GpuPowerProbe.cpp is 30u
    bool frameDcvsEnabled = false;     // machdep.muyu_gpu_frame_dcvs (runtime default ON in GpuPowerProbe.cpp)
    uint64_t wiRemainingNs = 0ull;     // remaining ns to frame/work-interval deadline
    uint64_t wiWorkEstNs = 0ull;       // predicted GPU/frame work duration in ns
    uint32_t queueDepth = 0u;          // in-flight submits (submitted - retired)
    bool hasDeadlineHint = false;      // true when wiRemainingNs/wiWorkEstNs reflect an active deadline
    unsigned activeFloorLevel = 0u;    // 0 = off (Balanced/Battery), 1..11 = active-burst floor (bounded by top & caps)
    uint64_t activeHoldNs = kActiveFloorHoldNs; // hold duration after active 3D/compute work before idle decay
    uint32_t cpuThermalStage = 0u;     // 0=nominal, >=1=CPU warm/hot/emerg (suppresses light-UI active-floor spikes)
};

// Pure deadline-aware GPU OPP floor (clean-room EDF/slack concept; no GPL code copied).
// Strictly bounded to [floor, top] and capped by effectiveCap (thermal cap always wins).
inline unsigned computeGpuFrameDeadlineLevel(uint64_t remainingNs, uint64_t predWorkNs,
                                             uint32_t curMhz, uint32_t queueDepth,
                                             unsigned curLevel, unsigned floor, unsigned top,
                                             unsigned effectiveCap, bool *isSlackOut = nullptr)
{
    if (isSlackOut) *isSlackOut = false;
    if (!predWorkNs && queueDepth < 2u) return 0u;
    const unsigned cap = (effectiveCap && effectiveCap < top) ? effectiveCap : top;
    // Queue backlog or missed deadline bumps up immediately.
    if (queueDepth >= 2u || (predWorkNs > 0ull && remainingNs == 0ull)) {
        const unsigned bumped = (curLevel < top) ? (curLevel + 1u) : top;
        const unsigned target = (bumped < floor) ? floor : bumped;
        return thermalLimit(target, cap);
    }
    const uint64_t baseMhz = curMhz ? uint64_t(curMhz) : uint64_t(kGpuMHz[floor]);
    const __uint128_t num = __uint128_t(predWorkNs) * __uint128_t(baseMhz);
    const __uint128_t den = __uint128_t(remainingNs);
    const uint64_t topMhz = uint64_t(kGpuMHz[top]);
    uint64_t clampedMhz = topMhz;
    if (num < __uint128_t(topMhz) * den) {
        // Exact ceil(num / den) via binary search (avoids 128-bit division / ___udivti3 in kexts).
        uint64_t lo = 0ull, hi = topMhz;
        while (lo < hi) {
            const uint64_t mid = lo + ((hi - lo) >> 1);
            if (__uint128_t(mid) * den >= num) hi = mid;
            else lo = mid + 1ull;
        }
        clampedMhz = lo;
    }
    const unsigned needLvl = gpuLevelFor(clampedMhz, top);
    // Slack when required frequency is comfortably below the previous OPP step (<= 85% of current).
    if (isSlackOut && curLevel > floor && __uint128_t(predWorkNs) * 100u <= __uint128_t(remainingNs) * 85u) {
        *isSlackOut = true;
    }
    const unsigned target = (needLvl < floor) ? floor : needLvl;
    return thermalLimit(target, cap);
}

struct GpuDcvsDecision {
    unsigned wantLevel = 1u;
    unsigned reason = 0u;      // 1=high/run/deadline, 2=need-up, 3=step-down/cap, 4=idle-floor, 5=touch, 6=wake, 7=floor
    bool active = false;
    bool idle = false;
    bool deepIdle = false;
    uint64_t needMhz = 0;
    bool voteChanged = false;
    bool tapBoostStarted = false;
    bool wakeBoostStarted = false;
    unsigned effectiveCapLevel = 11u;
    bool displayWakeSuppressed = false;
    unsigned frameDcvsFloorLevel = 0u;
    bool frameDcvsHit = false;
    bool activeFloorHeld = false;
};

struct GpuDcvsState {
    unsigned cur = 1u;
    unsigned down = 0u;
    unsigned hold = 0u;
    unsigned touchStreak = 0u;
    uint32_t lastTouchCount = 0u;
    bool idle = false;
    uint64_t idleSinceNs = 0u;
    uint64_t runNs = 0u;
    uint64_t lastTouchNs = 0u;
    uint64_t tapEndNs = 0u;
    uint64_t dragEndNs = 0u;
    uint64_t dragTurboEndNs = 0u;
    uint64_t wakeEndNs = 0u;
    uint32_t frameStreak = 0u;
    uint64_t lastFrameNs = 0u;
    uint64_t frameHoldEndNs = 0u;
    uint32_t turboHighStreak = 0u;
    uint32_t dragDeadlineStreak = 0u;
    uint32_t heavyRenderStreak = 0u;
    uint64_t utilDtNs = 0u;
    uint64_t utilBusyNs = 0u;
    uint32_t frameSlackStreak = 0u;
    uint64_t activeFloorEndNs = 0u;
    bool activeFloorFromHeavy = false;

    void resetTiming(uint64_t nowNs, uint32_t curTouches) {
        runNs = 0u;
        down = 0u;
        idleSinceNs = nowNs;
        lastTouchCount = curTouches;
        frameStreak = 0u;
        lastFrameNs = 0u;
        frameHoldEndNs = 0u;
        turboHighStreak = 0u;
        dragDeadlineStreak = 0u;
        heavyRenderStreak = 0u;
        utilDtNs = 0u;
        utilBusyNs = 0u;
        frameSlackStreak = 0u;
        activeFloorEndNs = 0u;
        activeFloorFromHeavy = false;
    }

    GpuDcvsDecision step(const GpuDcvsSample &in) {
        GpuDcvsDecision out{};
        const unsigned floor = (in.floor < 1u) ? 1u : (in.floor > 11u ? 11u : in.floor);
        const unsigned top = (in.top < floor) ? floor : (in.top > 11u ? 11u : in.top);
        const uint64_t dt = in.dtNs ? in.dtNs : 1ull;
        const uint64_t busyNs = (in.busyNs > dt) ? dt : in.busyNs;

        // Ignore sub-0.5% XO counter noise (GMU keeps a tiny background tick baseline).
        const bool active = (busyNs * 200ull >= dt) || in.ringBusy;
        // Integrate busy/dt over at least kUtilWindowNs (12 ms) so 1-4 ms event wakeups
        // cannot alias an active GPU burst within a light frame into a >=55%/85% L11 spike.
        utilDtNs += dt;
        utilBusyNs += busyNs;
        const bool utilReady = (utilDtNs >= kUtilWindowNs);
        const uint64_t evalDt = utilReady ? utilDtNs : dt;
        const uint64_t evalBusy = utilReady ? ((utilBusyNs > utilDtNs) ? utilDtNs : utilBusyNs) : busyNs;
        if (utilReady) {
            utilDtNs = 0u;
            utilBusyNs = 0u;
        }
        const bool utilActive = (evalBusy * 200ull >= evalDt) || in.ringBusy;
        const uint64_t need = (evalBusy * uint64_t(kGpuMHz[cur]) * 2ull) / evalDt;
        const unsigned nomTop = (kNominalTop < top) ? kNominalTop : top;

        unsigned want = cur;
        unsigned reason = 0u;
        const unsigned turboPct = (in.turboBusyPct >= 30u && in.turboBusyPct <= 95u) ? in.turboBusyPct : kTurboBusyPct;
        const unsigned turboExitPct = (turboPct < kTurboExitBusyPct)
            ? (turboPct > 10u ? turboPct - 10u : turboPct)
            : kTurboExitBusyPct;
        const unsigned turboSpikePct = (turboPct + 5u <= 95u) ? (turboPct + 5u) : turboPct;
        if (utilReady) {
            runNs = (evalBusy * 100ull >= evalDt * 95ull) ? (runNs + evalDt) : 0ull;
            if (evalBusy * 100ull >= evalDt * turboPct) {
                if (turboHighStreak < 8u) ++turboHighStreak;
            } else {
                turboHighStreak = 0u;
            }
            if (in.deadlineBoost && evalBusy * 100ull >= evalDt * turboPct) {
                if (dragDeadlineStreak < 8u) ++dragDeadlineStreak;
            } else {
                dragDeadlineStreak = 0u;
            }
            if (evalBusy * 100ull > evalDt * turboSpikePct || runNs >= 24000000ull ||
                (in.deadlineBoost && evalBusy * 100ull >= evalDt * turboPct)) {
                want = top;
                reason = 1u;
            } else {
                const bool allowTurboNeedUp = (turboHighStreak >= 2u);
                const unsigned upCap = allowTurboNeedUp ? top : ((cur > nomTop) ? cur : nomTop);
                const unsigned up = gpuLevelFor((need * 11ull) / 10ull, upCap);
                if (up > cur) {
                    want = up;
                    reason = 2u;
                } else if (utilActive) {
                    if (cur > nomTop) {
                        // In TURBO voltage tier (L10/L11, ACD 0xa02f5ffd): step directly back to nominal full-DDR
                        // L9 (950 MHz) once busy <= turboExitPct for 4 consecutive >=12ms windows.
                        if (evalBusy * 100ull <= evalDt * turboExitPct) {
                            if (++down >= 4u) {
                                want = nomTop;
                                reason = 3u;
                            }
                        } else {
                            down = 0u;
                        }
                    } else if (cur > floor && need * 10ull <= uint64_t(kGpuMHz[cur - 1u]) * 8ull) {
                        if (++down >= 4u + hold) {
                            want = cur - 1u;
                            reason = 3u;
                        }
                    } else {
                        down = 0u;
                    }
                } else if (in.nowNs >= idleSinceNs && (in.nowNs - idleSinceNs) >= kIdleDropNs) {
                    want = floor;
                    reason = 4u;
                }
            }
        }

        if (active) idleSinceNs = in.nowNs;
        const bool activeBurstWork = active || (in.queueDepth > 0u) || in.activeGpuRender;
        const bool cpuHot = (in.cpuThermalStage >= 1u);
        const bool queueOrRenderHeavy = (in.queueDepth >= 2u) || in.activeGpuRender;
        const bool windowHeavy = utilReady && (evalBusy * 100ull >= evalDt * kHotCpuActiveFloorBusyPct);
        const bool heavyGpuLoad = queueOrRenderHeavy || windowHeavy;
        if (in.activeFloorLevel > 0u) {
            if (cpuHot && !activeFloorFromHeavy && !heavyGpuLoad) {
                activeFloorEndNs = 0u;
            }
            const bool canEngageActiveFloor = cpuHot ? heavyGpuLoad : activeBurstWork;
            if (canEngageActiveFloor) {
                if (!active) idleSinceNs = in.nowNs;
                const uint64_t holdNs = in.activeHoldNs ? in.activeHoldNs : kActiveFloorHoldNs;
                const uint64_t holdEnd = in.nowNs + holdNs;
                if (activeFloorEndNs < holdEnd) activeFloorEndNs = holdEnd;
                if (heavyGpuLoad) activeFloorFromHeavy = true;
                else if (utilReady && !cpuHot) activeFloorFromHeavy = false;
            } else if (!cpuHot && utilReady && !heavyGpuLoad) {
                activeFloorFromHeavy = false;
            }
            if (in.nowNs >= activeFloorEndNs) activeFloorFromHeavy = false;
        } else {
            activeFloorFromHeavy = false;
        }
        const bool inActiveFloor = (in.activeFloorLevel > 0u) && (in.nowNs < activeFloorEndNs);
        out.activeFloorHeld = inActiveFloor;
        if (utilReady && !utilActive && !inActiveFloor && cur == floor && want == floor) idle = true;
        if ((active || inActiveFloor) && idle) {
            idle = false;
            if (active) {
                wakeEndNs = in.nowNs + kWakeHoldNs;
                out.wakeBoostStarted = true;
            }
        }

        if (in.dragHoldNs > 0ull && in.touchCount != lastTouchCount) {
            lastTouchCount = in.touchCount;
            if (lastTouchNs != 0ull && in.nowNs >= lastTouchNs && (in.nowNs - lastTouchNs) <= kTouchStreakGapNs) {
                if (touchStreak < 8u) ++touchStreak;
            } else {
                touchStreak = 1u;
            }
            lastTouchNs = in.nowNs;

            const uint64_t tapHold = (in.dragHoldNs < kTapHoldMaxNs) ? in.dragHoldNs : kTapHoldMaxNs;
            if (in.nowNs >= tapEndNs && in.nowNs >= dragEndNs) {
                out.tapBoostStarted = true;
            }
            if (tapEndNs < in.nowNs + tapHold) tapEndNs = in.nowNs + tapHold;
            if (touchStreak >= 3u) {
                if (dragEndNs < in.nowNs + in.dragHoldNs) dragEndNs = in.nowNs + in.dragHoldNs;
            }
        } else if (in.dragHoldNs == 0ull) {
            lastTouchCount = in.touchCount;
        }

        // Track active display cadence from swap deadlines: consecutive frames within kFrameHoldNs
        // (or an active deadline boost) latch a 250 ms frame-stream hold (default L6 = 736 MHz) so light
        // bursts avoid ACV perfmode=8 and full 16.5 GB/s DDR voting while skipping repeated downclocks.
        // Under displayWakeMode == kDisplayWakeDesktop, suppress display-wake holds during sustained
        // heavy 3D rendering (>=60% busy for 6+ utilization windows without touch, or activeGpuRender).
        const bool inDrag = (in.dragHoldNs > 0ull) && (in.nowNs < dragEndNs);
        const bool inTap = (in.dragHoldNs > 0ull) && (in.nowNs < tapEndNs);
        if (utilReady) {
            if (!inDrag && !inTap && evalBusy * 100ull >= evalDt * 60ull) {
                if (heavyRenderStreak < 16u) ++heavyRenderStreak;
            } else if (evalBusy * 100ull < evalDt * 50ull || inDrag || inTap) {
                heavyRenderStreak = 0u;
            }
        }
        const bool sustainedHeavyRender = in.activeGpuRender || (heavyRenderStreak >= 6u);
        const bool allowDisplayWake =
            (in.displayWakeMode == kDisplayWakeAlways) ||
            (in.displayWakeMode == kDisplayWakeDesktop && !sustainedHeavyRender);
        out.displayWakeSuppressed = !allowDisplayWake && (in.deadlineBoost || in.frameActivity);

        if (allowDisplayWake && (in.frameActivity || in.deadlineBoost)) {
            if (lastFrameNs != 0ull && in.nowNs >= lastFrameNs && (in.nowNs - lastFrameNs) <= kFrameHoldNs) {
                if (frameStreak < 8u) ++frameStreak;
            } else {
                frameStreak = 1u;
            }
            lastFrameNs = in.nowNs;
            if (in.deadlineBoost || frameStreak >= 2u) {
                if (frameHoldEndNs < in.nowNs + kFrameHoldNs) {
                    frameHoldEndNs = in.nowNs + kFrameHoldNs;
                }
            }
        } else if (!allowDisplayWake) {
            frameStreak = 0u;
            frameHoldEndNs = 0u;
        }
        const bool inFrameHold = allowDisplayWake && (in.nowNs < frameHoldEndNs);

        // Tiered touch boost:
        //   - Single tap (<3 events): L6 (736 MHz) avoids max DDR ACV perfmode=8.
        //   - Sustained drag (>=3 events): L9 (950 MHz, full 16.5 GB/s DDR) for dragHoldNs, or
        //     L11 (1100 MHz) turbo latch (250 ms) once busy >= kTurboBusyPct (2 windows or deadline) or >75% spike.
        if (inDrag) {
            if (utilReady && (turboHighStreak >= 2u || dragDeadlineStreak >= 1u ||
                              evalBusy * 100ull > evalDt * turboSpikePct)) {
                const uint64_t turboHold = (in.dragHoldNs < kDragTurboHoldNs) ? in.dragHoldNs : kDragTurboHoldNs;
                if (dragTurboEndNs < in.nowNs + turboHold) {
                    dragTurboEndNs = in.nowNs + turboHold;
                }
            }
            const bool dragTurbo = (in.nowNs < dragTurboEndNs);
            const unsigned dragLvl = dragTurbo ? top : (kDragBoostLevel < top ? kDragBoostLevel : top);
            if (want < dragLvl) {
                want = dragLvl;
                reason = 5u;
            }
        } else if (inTap) {
            const unsigned tapLvl = (kTapBoostLevel < top) ? kTapBoostLevel : top;
            if (want < tapLvl) {
                want = tapLvl;
                reason = 5u;
            }
        }

        if (allowDisplayWake && in.deadlineBoost) {
            const unsigned dlLvl = (utilReady && (turboHighStreak >= 2u || dragDeadlineStreak >= 1u ||
                                                  evalBusy * 100ull > evalDt * turboSpikePct))
                ? top
                : (kDeadlineBoostLevel < top ? kDeadlineBoostLevel : top);
            if (want < dlLvl) {
                want = dlLvl;
                reason = 9u;
            }
        }
        if (inFrameHold) {
            const unsigned holdCfg = (in.frameHoldLevel >= 1u && in.frameHoldLevel <= 11u)
                ? in.frameHoldLevel
                : kFrameHoldLevel;
            const unsigned frameLvl = (holdCfg < top) ? holdCfg : top;
            if (want < frameLvl) {
                want = frameLvl;
                reason = 9u;
            }
        } else if (!in.deadlineBoost && !inDrag && !inTap && in.nowNs < wakeEndNs) {
            const uint32_t curDouble = kGpuMHz[cur] * 2u;
            const uint32_t wakeMhz = (curDouble > 578u) ? (curDouble < 736u ? curDouble : 736u) : 578u;
            const unsigned wakeLvl = gpuLevelFor(wakeMhz, top);
            if (want < wakeLvl) {
                want = wakeLvl;
                reason = 6u;
            }
        }

        if (inActiveFloor) {
            const unsigned afLvl = (in.activeFloorLevel < top) ? in.activeFloorLevel : top;
            if (want < afLvl) {
                want = afLvl;
                reason = 7u;
            }
        }
        if (want < floor) {
            want = floor;
            reason = 7u;
        }
        GpuCeilingSlots ceilings{};
        ceilings.set(kCeilingSlotThermal, in.thermalCapLevel);
        ceilings.set(kCeilingSlotPowerMode, in.powerCapLevel);
        ceilings.set(kCeilingSlotExternal, in.extCapLevel);
        const unsigned effectiveCap = ceilings.effective(top);
        // Thermal protection must outrank even an explicit performance floor.
        const unsigned policyCap = (effectiveCap < floor) ? floor : effectiveCap;
        const unsigned finalCap = thermalLimit(policyCap, in.thermalCapLevel);

        // Frame-deadline GPU DCVS floor (machdep.muyu_gpu_frame_dcvs, runtime default ON in GpuPowerProbe.cpp).
        // Shares Idea #1 work-interval / swap-deadline telemetry + ring queue depth;
        // 4 consecutive slack frames allow stepping down 1 level; backlog/miss bumps immediately.
        if (in.frameDcvsEnabled && (in.hasDeadlineHint || in.queueDepth >= 2u)) {
            bool isSlack = false;
            const unsigned fdLvl = computeGpuFrameDeadlineLevel(
                in.hasDeadlineHint ? in.wiRemainingNs : 1ull,
                in.hasDeadlineHint ? in.wiWorkEstNs : 0ull,
                kGpuMHz[cur], in.queueDepth, cur, floor, top, finalCap, &isSlack);
            out.frameDcvsFloorLevel = fdLvl;
            if (isSlack) {
                if (!inDrag && !inFrameHold && !inActiveFloor) {
                    if (frameSlackStreak < 16u) ++frameSlackStreak;
                    if (frameSlackStreak >= 4u && want >= cur && want > floor && fdLvl < want) {
                        const unsigned oneStep = (cur > floor) ? (cur - 1u) : floor;
                        const unsigned stepDown = (oneStep < fdLvl) ? fdLvl : oneStep;
                        want = (stepDown < floor) ? floor : stepDown;
                        reason = 3u;
                        frameSlackStreak = 0u;
                    }
                } else {
                    frameSlackStreak = 0u;
                }
            } else {
                frameSlackStreak = 0u;
                if (fdLvl > want) {
                    want = fdLvl;
                    reason = 9u;
                    out.frameDcvsHit = true;
                }
            }
        } else {
            frameSlackStreak = 0u;
        }

        if (want > finalCap) {
            want = finalCap;
            reason = 3u;
        }

        out.wantLevel = want;
        out.reason = reason;
        out.active = active;
        out.idle = idle;
        out.needMhz = need;
        out.effectiveCapLevel = finalCap;
        out.voteChanged = (want != cur);
        out.deepIdle = idle && cur == floor && want == floor && !(allowDisplayWake && in.deadlineBoost) &&
                       in.nowNs >= tapEndNs && in.nowNs >= dragEndNs && in.nowNs >= dragTurboEndNs &&
                       in.nowNs >= wakeEndNs && in.nowNs >= activeFloorEndNs &&
                       (!allowDisplayWake || in.nowNs >= frameHoldEndNs) &&
                       in.nowNs >= idleSinceNs && (in.nowNs - idleSinceNs) >= kDeepIdleWaitNs;
        return out;
    }

    void commitVote(unsigned newLevel, bool ok) {
        if (ok) {
            hold = (newLevel > cur) ? 1u : 0u;
            cur = newLevel;
            down = 0u;
        }
    }
};

} // namespace muyu_gpu_dcvs
