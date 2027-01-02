// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only SM8635 (cliffs / muyu) TSENS v2 thermal guard policy for MuyuThermal.
// Hardware layout verified directly from live-fdt.dts:
//   tsens0@0x0c228000 (14 sensors): s0=aoss-0, s1..2=cpuss-0..1, s3..10=cpu-1-0..3 (P-A720), s11..13=cpu-2-0-0..2 (Prime-X4)
//   tsens1@0x0c229000 (16 sensors): s0=aoss-1, s1..3=cpu-0-0..2 (E-A520), s4..7=nsp, s8..11=gpuss-0..3, s12..15=video/ddr/cam
//   tsens2@0x0c22a000 (5 sensors): s0=aoss-2, s1..4=mdmss-0..3
// Pure C++20 header (no IOKit dependencies) so host ASan/UBSan tests exercise the exact kernel code.
#pragma once

#include <stdint.h>

namespace muyu_thermal {

static constexpr uint64_t kTsens0Base = 0x0c228000ull;
static constexpr uint64_t kTsens1Base = 0x0c229000ull;
static constexpr uint64_t kTsens2Base = 0x0c22a000ull;
static constexpr uint32_t kTsensMapBytes = 0x1000u;
static constexpr unsigned kTsens0Count = 14u;
static constexpr unsigned kTsens1Count = 16u;
static constexpr unsigned kTsens2Count = 5u;
static constexpr unsigned kChannelCount = kTsens0Count + kTsens1Count + kTsens2Count;
static_assert(kChannelCount <= 64);
static constexpr int32_t kCriticalDeci = 1070;
static constexpr uint32_t kTsensStatusBase = 0xa0u;
static constexpr uint32_t kTsensValidBit = 1u << 21;
static constexpr uint32_t kTsensTempMask = 0xfffu;
static constexpr int32_t kTempInvalidDeci = -2049;  // below 12-bit signed min (-2048)
static constexpr int32_t kPmicMinDeci = -400;       // -40.0 C
static constexpr int32_t kPmicMaxDeci = 1500;       // 150.0 C
static constexpr int32_t kMinPlausibleDeci = -200;   // -20.0 C
static constexpr int32_t kMaxPlausibleDeci = 1400;   // 140.0 C

static inline bool isValidTempDeci(int32_t deci) {
    return deci != kTempInvalidDeci && deci > -2000;
}

static inline bool isValidPmicDeci(int32_t deci) {
    return deci != kTempInvalidDeci && deci >= kPmicMinDeci && deci <= kPmicMaxDeci;
}

// Hysteresis thresholds in deci-Celsius (well below SM8635 95 C GPU passive / 110 C CPU passive / 115 C critical reset).
static constexpr int32_t kWarmSocEnter = 920;    // 92.0 C
static constexpr int32_t kWarmGpuEnter = 860;    // 86.0 C
static constexpr int32_t kWarmSocExit = 840;     // 84.0 C
static constexpr int32_t kWarmGpuExit = 780;     // 78.0 C

static constexpr int32_t kHotSocEnter = 990;     // 99.0 C
static constexpr int32_t kHotGpuEnter = 920;     // 92.0 C
static constexpr int32_t kHotSocExit = 920;      // 92.0 C
static constexpr int32_t kHotGpuExit = 850;      // 85.0 C

static constexpr int32_t kEmergSocEnter = 1050;  // 105.0 C
static constexpr int32_t kEmergGpuEnter = 970;   // 97.0 C
static constexpr int32_t kEmergSocExit = 980;    // 98.0 C
static constexpr int32_t kEmergGpuExit = 900;    // 90.0 C

// Profile::Performance CPU hysteresis thresholds in deci-Celsius (preserving 10 C margin below SM8635 115 C HW TSENS reset).
// Balanced / Battery / Low / AC / Unknown keep conservative 92/99/105 C CPU thresholds above.
static constexpr int32_t kPerfWarmSocEnter  = 940;  // 94.0 C
static constexpr int32_t kPerfWarmSocExit   = 860;  // 86.0 C
static constexpr int32_t kPerfHotSocEnter   = 1000; // 100.0 C
static constexpr int32_t kPerfHotSocExit    = 930;  // 93.0 C
static constexpr int32_t kPerfEmergSocEnter = 1050; // 105.0 C
static constexpr int32_t kPerfEmergSocExit  = 980;  // 98.0 C

// Profile::Performance GPU hysteresis thresholds in deci-Celsius:
// - Stage 1 Warm:      92.0 C enter / 86.0 C exit -> L10 (1000 MHz, vlvl 0x1a0)
// - Stage 2 Hot:       96.0 C enter / 91.0 C exit -> L7  ( 835 MHz, vlvl 0x140 NOM_L1: drops off TURBO
//                      rail 0x180..0x1b0, cutting V^2*f steeply while keeping 76% GPU perf & 87% DDR BW
//                      to arrest dT/dt and avoid hitting the 101 C -> 255 MHz cliff)
// - Stage 3 Emergency: 101.0 C enter / 95.0 C exit -> L1 ( 255 MHz, 0 ms debounce; preserves 14.0 C
//                      headroom below SM8635 115.0 C HW TSENS Stage-3 cold reset and 6.0 C below 107 C).
// Balanced / Battery / Low / AC / Unknown keep conservative 86/92/97 C GPU thresholds above.
static constexpr int32_t kPerfWarmGpuEnter  = 920;  // 92.0 C
static constexpr int32_t kPerfWarmGpuExit   = 860;  // 86.0 C
static constexpr int32_t kPerfHotGpuEnter   = 960;  // 96.0 C
static constexpr int32_t kPerfHotGpuExit    = 910;  // 91.0 C
static constexpr int32_t kPerfEmergGpuEnter = 1010; // 101.0 C
static constexpr int32_t kPerfEmergGpuExit  = 950;  // 95.0 C

// Rapid GPU thermal shock (dT/dt) protection: if gpuss-0..3 jumps >= +8.0 C in a single timed sample
// (<= 1000 ms) and lands >= 88.0 C (e.g. heat-soaked 758 GFLOPS burst exiting cool polling),
// bypass up-debounce and immediately engage at least Stage 1 (or Stage 2 if >= Hot enter).
static constexpr int32_t kGpuBurstDeltaDeci = 80;   // +8.0 C single-sample rise
static constexpr int32_t kGpuBurstFloorDeci = 880;  // >= 88.0 C post-jump temperature
static constexpr uint64_t kGpuBurstMaxDtMs  = 1000ull;

// Anti-oscillation debounce / dwell constants (eliminates 15 ms stage/band bang-bang thrashing).
static constexpr uint64_t kUntimedPoll = ~0ull;
static constexpr uint64_t kStageUpConfirmMs = 45ull;    // >= 2 samples spanning >= 45 ms
static constexpr uint8_t  kStageUpConfirmSamples = 3u;  // or 3 consecutive fast (15 ms) samples
static constexpr uint64_t kStageDownDwellMs = 500ull;   // minimum dwell before stepping down
static constexpr uint64_t kStageDownConfirmMs = 300ull; // continuous cooldown below exit before step-down

static constexpr uint32_t kInvalidStreakLimit = 5u;
// A single TSENS channel is useful for emergency escalation, but is not
// sufficient to clear a degraded-sensor fallback. This keeps one failed
// sensor from freezing the whole policy while requiring a small quorum for
// normal operation.
static constexpr uint16_t kMinimumValidSensors = 2u;
static constexpr uint32_t kWarmCpuCapPct = 75u;
static constexpr uint32_t kHotCpuCapPct = 40u;
static constexpr uint32_t kEmergCpuPct = 1u;     // sentinel: LUT index 0 (lowest OPP)
static constexpr uint32_t kWarmGpuCapLevel = 7u;      // 835 MHz (Balanced/Battery/Low/AC)
static constexpr uint32_t kHotGpuCapLevel = 4u;       // 633 MHz (Balanced/Battery/Low/AC)
static constexpr uint32_t kPerfWarmGpuCapLevel = 10u; // 1000 MHz (Performance, vlvl 0x1a0, -9% clock)
static constexpr uint32_t kPerfHotGpuCapLevel = 7u;   // 835 MHz (Performance, vlvl 0x140 NOM_L1: drops off TURBO rail, ~76% perf / 87% DDR BW)
static constexpr uint32_t kEmergGpuCapLevel = 1u;     // 255 MHz (hard safety in all profiles)

static inline int32_t signExtend12(uint32_t raw) {
    int32_t v = static_cast<int32_t>(raw & kTsensTempMask);
    if (v & 0x800) v -= 4096;
    return v;
}

static inline bool decodeTsensStatus(uint32_t raw, int32_t &deciOut) {
    if (!(raw & kTsensValidBit)) return false;
    const int32_t t = signExtend12(raw);
    if (t < kMinPlausibleDeci || t > kMaxPlausibleDeci) return false;
    deciOut = t;
    return true;
}

// Linux tsens-v2 get_temp_tsens_valid retry: up to 3 reads for VALID bit 21;
// if VALID stayed clear, accept two identical consecutive temperature readings.
template <typename ReadFn>
static inline bool readTsensSensor(ReadFn &&read32, unsigned sensor, int32_t &deciOut, bool *verified = nullptr) {
    if (verified) *verified = false;
    uint32_t reads[3] = {};
    for (unsigned r = 0; r < 3u; ++r) {
        reads[r] = read32(kTsensStatusBase + 4u * sensor);
        if (decodeTsensStatus(reads[r], deciOut)) {
            if (verified) *verified = true;
            return true;
        }
    }
    uint32_t matched = 0;
    if ((reads[0] & kTsensTempMask) == (reads[1] & kTsensTempMask)) matched = reads[1];
    else if ((reads[1] & kTsensTempMask) == (reads[2] & kTsensTempMask)) matched = reads[2];
    else return false;
    const int32_t t = signExtend12(matched);
    if (t < kMinPlausibleDeci || t > kMaxPlausibleDeci) return false;
    deciOut = t;
    return true;
}

// A reset of the producer counter must not look like a burst.
static inline bool frameDemand(uint64_t before, uint64_t after, uint64_t dtMs, unsigned fps) {
    return dtMs && after > before && after - before >= (dtMs * fps + 999ull) / 1000ull;
}

struct ThermalSample {
    int32_t socMaxDeci = kTempInvalidDeci;
    int32_t cpuMaxDeci = kTempInvalidDeci;
    int32_t cpu0Deci = kTempInvalidDeci;
    int32_t cpu1Deci = kTempInvalidDeci;
    int32_t cpu2Deci = kTempInvalidDeci;
    int32_t gpuMaxDeci = kTempInvalidDeci;
    int32_t videoDeci = kTempInvalidDeci, ddrDeci = kTempInvalidDeci, cameraDeci = kTempInvalidDeci;
    int32_t modemDeci = kTempInvalidDeci, aossDeci = kTempInvalidDeci;
    uint64_t criticalMask = 0;  // VALID samples only, packed 14 + 16 + 5
    uint64_t verifiedMask = 0;
    uint8_t hottestCtrl = 0;
    uint8_t hottestSensor = 0;
    uint16_t validCount = 0;
};

template <typename Read0Fn, typename Read1Fn, typename Read2Fn>
static inline ThermalSample sampleSm8635Tsens(bool has0, Read0Fn &&read0, bool has1, Read1Fn &&read1,
                                             bool has2, Read2Fn &&read2) {
    ThermalSample s{};
    auto scan = [&](unsigned ctrl, unsigned count, unsigned start, auto &read) {
        for (unsigned i = 0; i < count; ++i) {
            int32_t t = 0;
            bool verified = false;
            if (!readTsensSensor(read, i, t, &verified)) continue;
            ++s.validCount;
            if (verified) {
                s.verifiedMask |= 1ull << (start + i);
                if (t >= kCriticalDeci) s.criticalMask |= 1ull << (start + i);
            }
            if (t > s.socMaxDeci) {
                s.socMaxDeci = t;
                s.hottestCtrl = static_cast<uint8_t>(ctrl);
                s.hottestSensor = static_cast<uint8_t>(i);
            }
            if (!i && t > s.aossDeci) s.aossDeci = t;
            if (i && (!ctrl || (ctrl == 1 && i <= 3)) && t > s.cpuMaxDeci) s.cpuMaxDeci = t;
            if (ctrl == 0) {
                if (i >= 3 && i <= 10 && t > s.cpu1Deci) s.cpu1Deci = t;
                if (i >= 11 && i <= 13 && t > s.cpu2Deci) s.cpu2Deci = t;
            }
            if (ctrl == 1) {
                if (i >= 1 && i <= 3 && t > s.cpu0Deci) s.cpu0Deci = t;
                if (i >= 8 && i <= 11 && t > s.gpuMaxDeci) s.gpuMaxDeci = t;
                if (i == 12) s.videoDeci = t;
                if (i == 13) s.ddrDeci = t;
                if (i >= 14 && t > s.cameraDeci) s.cameraDeci = t;
            }
            if (ctrl == 2 && i && t > s.modemDeci) s.modemDeci = t;
        }
    };
    if (has0) scan(0, kTsens0Count, 0, read0);
    if (has1) scan(1, kTsens1Count, kTsens0Count, read1);
    if (has2) scan(2, kTsens2Count, kTsens0Count + kTsens1Count, read2);
    return s;
}

static inline int32_t cpuDomainTempDeci(const ThermalSample &sample) {
    return isValidTempDeci(sample.cpuMaxDeci) ? sample.cpuMaxDeci : sample.socMaxDeci;
}

struct ThermalDecision {
    uint32_t stage = 0;        // 0=nominal, 1=warm, 2=hot, 3=emergency
    uint32_t cpuPct = 0;       // 0=read-only, 1=emergency LUT[0], else clamped pct
    uint32_t gpuCapLevel = 0;  // 0=uncapped, else max GPU OPP index (1..11)
    bool changed = false;
    bool unreadableFallback = false;
    uint32_t cpuStage = 0;     // 0=nominal, 1=warm, 2=hot, 3=emergency (CPU/SoC domain)
};

// Event-driven IORegistry "thermal-state" (0..3) contract consumed by userland/power-bridge
// and mapped to macOS com.apple.system.thermalpressurelevel (OSThermalPressureLevel):
//   0 = Nominal  (cool / smooth band 0..1, hard stage 0)
//   1 = Moderate (smooth band >= 2 or hard stage 1 Warm / unreadable fallback)
//   2 = Trapping (hard stage 2 Hot)
//   3 = Sleeping (hard stage 3 Emergency or missingHot critical sensor loss)
static inline uint32_t thermalStateFromBandStage(uint32_t stage, uint32_t band, bool missingHot = false) {
    if (missingHot || stage >= 3u) return 3u;
    if (stage == 2u) return 2u;
    if (stage == 1u || band >= 2u) return 1u;
    return 0u;
}

// Transition-only gate so MuyuThermal publishes "thermal-state" and fires
// kIOMessageServicePropertyChange strictly when the state changes (zero churn).
struct ThermalStatePublisher {
    static constexpr uint32_t kUnset = 0xffffffffu;
    uint32_t last = kUnset;

    bool update(uint32_t next) {
        if (next == last) return false;
        last = next;
        return true;
    }
};

struct ThermalStepDebounce {
    uint64_t lastChangeMs = 0ull;
    bool hasLastChange = false;
    uint32_t pendingUpTarget = 0u;
    uint64_t pendingUpSinceMs = 0ull;
    uint8_t pendingUpSamples = 0u;
    uint64_t pendingDownSinceMs = 0ull;
    bool pendingDown = false;

    void resetPending() {
        pendingUpTarget = 0u;
        pendingUpSinceMs = 0ull;
        pendingUpSamples = 0u;
        pendingDownSinceMs = 0ull;
        pendingDown = false;
    }

    void markChanged(uint64_t nowMs) {
        lastChangeMs = nowMs;
        hasLastChange = true;
        resetPending();
    }

    bool hasPendingUp() const { return pendingUpSamples > 0u; }

    // Apply spike confirmation on non-emergency UP transitions and minimum dwell + continuous
    // cooldown confirmation on DOWN transitions. Levels >= immediateLevel (Emergency) or
    // forceTighten (leaving Performance -> Balanced) escalate immediately with zero delay.
    uint32_t apply(uint32_t cur, uint32_t rawNext, uint64_t nowMs,
                   uint32_t immediateLevel, bool forceTighten = false) {
        if (nowMs == kUntimedPoll) {
            return rawNext;
        }
        if (hasLastChange && nowMs < lastChangeMs) {
            lastChangeMs = nowMs;
        }
        if (rawNext == cur) {
            resetPending();
            return cur;
        }
        if (rawNext > cur) {
            pendingDown = false;
            pendingDownSinceMs = 0ull;
            if (rawNext >= immediateLevel || forceTighten) {
                markChanged(nowMs);
                return rawNext;
            }
            if (pendingUpSamples == 0u || nowMs < pendingUpSinceMs) {
                pendingUpTarget = rawNext;
                pendingUpSinceMs = nowMs;
                pendingUpSamples = 1u;
            } else {
                if (rawNext < pendingUpTarget) pendingUpTarget = rawNext;
                if (pendingUpSamples < 255u) ++pendingUpSamples;
            }
            const uint64_t elapsed = nowMs - pendingUpSinceMs;
            if (pendingUpSamples >= kStageUpConfirmSamples ||
                (pendingUpSamples >= 2u && elapsed >= kStageUpConfirmMs)) {
                const uint32_t confirmed = pendingUpTarget;
                markChanged(nowMs);
                return confirmed;
            }
            return cur;
        }
        // rawNext < cur (cooldown / step down): enforce minimum dwell + continuous cool confirmation.
        pendingUpTarget = 0u;
        pendingUpSinceMs = 0ull;
        pendingUpSamples = 0u;
        if (!pendingDown || nowMs < pendingDownSinceMs) {
            pendingDown = true;
            pendingDownSinceMs = nowMs;
        }
        const bool dwellMet = !hasLastChange || (nowMs - lastChangeMs >= kStageDownDwellMs);
        const bool coolMet = (nowMs - pendingDownSinceMs >= kStageDownConfirmMs);
        if (dwellMet && coolMet) {
            const uint32_t next = (cur > 0u) ? (cur - 1u) : 0u;
            markChanged(nowMs);
            return next;
        }
        return cur;
    }
};

struct ThermalGuardState {
    uint32_t stage = 0;
    uint32_t cpuStage = 0;
    uint32_t gpuStage = 0;
    uint32_t effCpuStage = 0;
    uint32_t effGpuStage = 0;
    uint32_t lastGpuCapLevel = 0;
    uint32_t invalidStreak = 0;
    bool everValid = false;
    bool unreadableActive = false;
    bool cpuCouple = false; // rollback: true restores legacy GPU->CPU Warm/Hot coupling
    int32_t peakDeci = kTempInvalidDeci;
    int32_t prevGpuDeci = kTempInvalidDeci;
    uint64_t prevGpuMs = 0ull;
    bool hasPrevGpu = false;
    ThermalStepDebounce cpuDebounce{};
    ThermalStepDebounce gpuDebounce{};
    bool lastPerfProfile = false;

    bool hasPendingUp() const {
        return cpuDebounce.hasPendingUp() || gpuDebounce.hasPendingUp();
    }

    static inline uint32_t stepDomain(uint32_t cur, int32_t temp, int32_t wEnter, int32_t wExit,
                                      int32_t hEnter, int32_t hExit, int32_t eEnter, int32_t eExit) {
        if (temp >= eEnter) return 3u;
        if (temp >= hEnter) {
            if (cur < 2u) return 2u;
            if (cur == 3u && temp <= eExit) return 2u;
            return cur;
        }
        if (temp >= wEnter) {
            if (cur < 1u) return 1u;
            if (cur == 3u && temp <= eExit) return 2u;
            if (cur == 2u && temp <= hExit) return 1u;
            return cur;
        }
        if (cur == 3u && temp <= eExit) cur = 2u;
        if (cur == 2u && temp <= hExit) cur = 1u;
        if (cur == 1u && temp <= wExit) cur = 0u;
        return cur;
    }

    static inline uint32_t cpuPctForStage(uint32_t basePct, uint32_t st) {
        if (!basePct) return 0u;
        if (st >= 3u) return kEmergCpuPct;
        if (st == 2u) return basePct < kHotCpuCapPct ? basePct : kHotCpuCapPct;
        if (st == 1u) return basePct < kWarmCpuCapPct ? basePct : kWarmCpuCapPct;
        return basePct;
    }

    static inline uint32_t gpuCapForStage(uint32_t st, bool perfProfile = false) {
        if (st >= 3u) return kEmergGpuCapLevel;
        if (st == 2u) return perfProfile ? kPerfHotGpuCapLevel : kHotGpuCapLevel;
        if (st == 1u) return perfProfile ? kPerfWarmGpuCapLevel : kWarmGpuCapLevel;
        return 0u;
    }

    ThermalDecision update(const ThermalSample &sample, uint32_t basePct,
                           bool perfProfile = false, uint64_t nowMs = kUntimedPoll) {
        const uint32_t prevStage = stage;
        const bool prevUnreadable = unreadableActive;
        const bool tightening = lastPerfProfile && !perfProfile;

        const bool belowQuorum = sample.validCount < kMinimumValidSensors;
        if (sample.validCount > 0u)
            everValid = true;
        if (belowQuorum) {
            ++invalidStreak;
            const uint32_t limit = everValid ? kInvalidStreakLimit : 3u;
            if (invalidStreak >= limit) {
                unreadableActive = true;
                if (cpuStage < 1u) {
                    cpuStage = 1u;
                    if (nowMs != kUntimedPoll) cpuDebounce.markChanged(nowMs);
                }
                if (gpuStage < 1u) {
                    gpuStage = 1u;
                    if (nowMs != kUntimedPoll) gpuDebounce.markChanged(nowMs);
                }
            }
        } else {
            invalidStreak = 0u;
            unreadableActive = false;
        }
        if (sample.validCount > 0u) {
            // Keep using every valid channel, including a lone hot channel,
            // so a partial readout can still trigger stronger protection.
            if (sample.socMaxDeci > peakDeci) peakDeci = sample.socMaxDeci;

            const int32_t socWarmEnter  = perfProfile ? kPerfWarmSocEnter  : kWarmSocEnter;
            const int32_t socWarmExit   = perfProfile ? kPerfWarmSocExit   : kWarmSocExit;
            const int32_t socHotEnter   = perfProfile ? kPerfHotSocEnter   : kHotSocEnter;
            const int32_t socHotExit    = perfProfile ? kPerfHotSocExit    : kHotSocExit;
            const int32_t socEmergEnter = perfProfile ? kPerfEmergSocEnter : kEmergSocEnter;
            const int32_t socEmergExit  = perfProfile ? kPerfEmergSocExit  : kEmergSocExit;
            const int32_t cpuTemp = cpuCouple ? sample.socMaxDeci : cpuDomainTempDeci(sample);
            uint32_t rawCpuStage = stepDomain(
                cpuStage, cpuTemp, socWarmEnter, socWarmExit,
                socHotEnter, socHotExit, socEmergEnter, socEmergExit);
            // Whole-SoC emergency backstop (e.g. non-CPU/GPU hotspot >= 105.0 C) with exit hysteresis.
            if (!cpuCouple && isValidTempDeci(sample.socMaxDeci)) {
                if (sample.socMaxDeci >= socEmergEnter) {
                    rawCpuStage = 3u;
                } else if (cpuStage == 3u && sample.socMaxDeci > socEmergExit) {
                    rawCpuStage = 3u;
                }
            }
            const int32_t gpuWarmEnter  = perfProfile ? kPerfWarmGpuEnter  : kWarmGpuEnter;
            const int32_t gpuWarmExit   = perfProfile ? kPerfWarmGpuExit   : kWarmGpuExit;
            const int32_t gpuHotEnter   = perfProfile ? kPerfHotGpuEnter   : kHotGpuEnter;
            const int32_t gpuHotExit    = perfProfile ? kPerfHotGpuExit    : kHotGpuExit;
            const int32_t gpuEmergEnter = perfProfile ? kPerfEmergGpuEnter : kEmergGpuEnter;
            const int32_t gpuEmergExit  = perfProfile ? kPerfEmergGpuExit  : kEmergGpuExit;
            uint32_t rawGpuStage = stepDomain(
                gpuStage, sample.gpuMaxDeci, gpuWarmEnter, gpuWarmExit,
                gpuHotEnter, gpuHotExit, gpuEmergEnter, gpuEmergExit);
            bool gpuBurst = false;
            if (nowMs != kUntimedPoll && isValidTempDeci(sample.gpuMaxDeci)) {
                if (hasPrevGpu && nowMs >= prevGpuMs && (nowMs - prevGpuMs) <= kGpuBurstMaxDtMs &&
                    sample.gpuMaxDeci >= kGpuBurstFloorDeci &&
                    (sample.gpuMaxDeci - prevGpuDeci) >= kGpuBurstDeltaDeci) {
                    gpuBurst = true;
                    if (rawGpuStage < 1u) rawGpuStage = 1u;
                }
                prevGpuDeci = sample.gpuMaxDeci;
                prevGpuMs = nowMs;
                hasPrevGpu = true;
            } else if (nowMs == kUntimedPoll) {
                hasPrevGpu = false;
            }

            cpuStage = cpuDebounce.apply(cpuStage, rawCpuStage, nowMs, 3u, tightening);
            gpuStage = gpuDebounce.apply(gpuStage, rawGpuStage, nowMs, 3u, tightening || gpuBurst);
        }
        lastPerfProfile = perfProfile;

        stage = (cpuStage >= gpuStage) ? cpuStage : gpuStage;
        // Decouple GPU cap from CPU Warm/Hot: GPU is capped only on sustained gpuStage
        // (or unreadable fallback, which elevates gpuStage >= 1) or true stage >= 3 Emergency.
        const uint32_t cpuEffGpu = (cpuStage >= 3u) ? 3u : 0u;
        const uint32_t nextEffGpu = (gpuStage >= cpuEffGpu) ? gpuStage : cpuEffGpu;
        // Mirror cpuEffGpu: unless cpuCouple is enabled, decouple CPU cap from GPU Warm/Hot
        // so GPU heat does not clamp all 8 CPU cores. GPU Emergency (>= 3) or unreadable
        // fallback (which elevates cpuStage >= 1) still clamps CPU.
        const uint32_t gpuEffCpu = (gpuStage >= 3u) ? 3u : 0u;
        const uint32_t nextEffCpu = cpuCouple
            ? stage
            : ((cpuStage >= gpuEffCpu) ? cpuStage : gpuEffCpu);

        ThermalDecision d{};
        d.stage = stage;
        d.cpuStage = cpuStage;
        d.cpuPct = cpuPctForStage(basePct, nextEffCpu);
        d.gpuCapLevel = gpuCapForStage(nextEffGpu, perfProfile && !unreadableActive);
        d.changed = (stage != prevStage) || (nextEffCpu != effCpuStage) || (nextEffGpu != effGpuStage) ||
                    (d.gpuCapLevel != lastGpuCapLevel) || (unreadableActive != prevUnreadable);
        d.unreadableFallback = unreadableActive;
        effCpuStage = nextEffCpu;
        effGpuStage = nextEffGpu;
        lastGpuCapLevel = d.gpuCapLevel;
        return d;
    }
};

static inline unsigned targetLutIndex(unsigned count, uint32_t targetPct) {
    if (count < 2u) return 0u;
    if (targetPct == kEmergCpuPct) return 0u;
    unsigned idx = ((count - 1u) * targetPct) / 100u;
    if (idx < 1u) idx = 1u;
    if (idx >= count) idx = count - 1u;
    return idx;
}

struct CpuEpssTargets {
    uint32_t pct[3] = {0u, 0u, 0u}; // dom0=E-A520, dom1=P-A720, dom2=Prime-X4
    bool operator==(const CpuEpssTargets &o) const {
        return pct[0] == o.pct[0] && pct[1] == o.pct[1] && pct[2] == o.pct[2];
    }
    bool operator!=(const CpuEpssTargets &o) const { return !(*this == o); }
};

static inline CpuEpssTargets computeDomainCpuPcts(uint32_t basePct, uint32_t primeCapPct, uint32_t idlePct,
                                                  bool active, uint32_t thermalCpuPct) {
    CpuEpssTargets out{};
    if (!basePct) return out;
    const uint32_t cap = (thermalCpuPct != 0u) ? thermalCpuPct : basePct;
    if (cap == kEmergCpuPct) {
        out.pct[0] = out.pct[1] = out.pct[2] = kEmergCpuPct;
        return out;
    }
    auto clampCap = [cap](uint32_t v) -> uint32_t { return v < cap ? v : cap; };
    if (!active && idlePct > 0u) {
        const uint32_t idle = idlePct < basePct ? idlePct : basePct;
        const uint32_t c = clampCap(idle);
        out.pct[0] = out.pct[1] = out.pct[2] = c;
        return out;
    }
    const uint32_t primeBase = (primeCapPct > 0u && primeCapPct < basePct) ? primeCapPct : basePct;
    out.pct[0] = clampCap(basePct);
    out.pct[1] = clampCap(basePct);
    out.pct[2] = clampCap(primeBase);
    return out;
}

// Per-cluster activity delta derived from ArmCpu armcpu_core_timer[0..7] + armcpu_core_sgi[0..7],
// and (when available) true counter-based busy % from piano_cpuidle_snapshot_ticks.
struct CoreActivityDelta {
    uint32_t eEvents = 0;   // cpu0..2 (E-A520)
    uint32_t pEvents = 0;   // cpu3..6 (P-A720)
    uint32_t xEvents = 0;   // cpu7    (Prime-X4)
    uint64_t dtMs = 1000ull;
    bool hasBusyPct = false;
    uint8_t eBusyPct = 0;
    uint8_t pBusyPct = 0;
    uint8_t xBusyPct = 0;
    uint8_t pMaxBusyPct = 0; // peak single-core busy % across P-cluster (cpu3..6)
};

struct SmartCpuGovInput {
    uint32_t basePct = 0;
    uint32_t midPct = 0;
    uint32_t primePct = 0;
    uint32_t idlePct = 0;
    bool touchActive = false;
    bool sustainedDrag = false;
    bool compositorBusy = false;
    CoreActivityDelta activity{};
    uint32_t perfPct = 0; // optional dom1 (P-A720) override; 0 inherits basePct
};

// SM8635 hardware VLUT cliffs (silicon-verified):
// - dom0 (E-A520, lut=15): idx 8=1344MHz@676mV (58%), idx 9=1478MHz@704mV (65%), idx 10=1594MHz@800mV (+96mV cliff)
// - dom1 (P-A720, lut=20) & dom2 (Prime-X4, lut=18) share APC1 with SRB=1:
//   dom1 idx 9=1594MHz@704mV (48%) keeps dom2 <= 1651MHz@704mV; dom1 idx 13=2074MHz@800mV (70%) saves -28mV vs idx 14 (828mV).
static constexpr uint32_t kDom0InteractiveMaxPct = 65u; // dom0 idx 9 = 1478 MHz @ 704 mV
static constexpr uint32_t kDom0BackgroundMaxPct  = 58u; // dom0 idx 8 = 1344 MHz @ 676 mV
static constexpr uint32_t kDom1BackgroundMaxPct  = 48u; // dom1 idx 9 = 1594 MHz @ 704 mV (locks SRB dom2 <= 704 mV)
static constexpr uint32_t kDom2BackgroundMaxPct  = 40u; // dom2 idx 6 = 1325 MHz @ 660 mV

// Proportional pre-LMh thermal taper starting at 77.0 C (4.0 C hysteresis per band)
// so software steps cleanly onto the 800 mV VLUT plateau before SM8635's ~80.8 C LMh cliff.
static constexpr int32_t kSmoothB1Enter = 770; // 77.0 C
static constexpr int32_t kSmoothB1Exit  = 730; // 73.0 C
static constexpr int32_t kSmoothB2Enter = 830; // 83.0 C
static constexpr int32_t kSmoothB2Exit  = 790; // 79.0 C
static constexpr int32_t kSmoothB3Enter = 900; // 90.0 C
static constexpr int32_t kSmoothB3Exit  = 860; // 86.0 C

// Opt-in Performance-profile burst window (4.0 C hysteresis per band).
// Aligned with Performance ThermalGuardState CPU limits (Warm 94/86 C -> 75%, Hot 100/93 C -> 40%,
// Emergency 105/98 C -> 1%) preserving 10 C margin below SM8635's 115 C HW TSENS reset; Balanced/Battery
// retain 77/83/90 C smooth bands and conservative 92/99/105 C hard limits.
static constexpr int32_t kSmoothPerfB1Enter = 920;  // 92.0 C
static constexpr int32_t kSmoothPerfB1Exit  = 880;  // 88.0 C
static constexpr int32_t kSmoothPerfB2Enter = 960;  // 96.0 C
static constexpr int32_t kSmoothPerfB2Exit  = 920;  // 92.0 C
static constexpr int32_t kSmoothPerfB3Enter = 1000; // 100.0 C
static constexpr int32_t kSmoothPerfB3Exit  = 960;  // 96.0 C

struct SmoothThermalState {
    uint32_t band = 0;
    ThermalStepDebounce bandDebounce{};
    bool lastPerfProfile = false;
    bool cpuCouple = false; // rollback: true uses whole-SoC socMaxDeci instead of CPU domain temp

    bool hasPendingUp() const { return bandDebounce.hasPendingUp(); }

    void markTightened(uint64_t nowMs) {
        if (nowMs != kUntimedPoll) bandDebounce.markChanged(nowMs);
        lastPerfProfile = false;
    }

    static inline CpuEpssTargets capsForBand(uint32_t b, bool perfProfile = false) {
        if (perfProfile) {
            switch (b) {
                case 1u:  return CpuEpssTargets{{75u, 80u, 85u}};
                case 2u:  return CpuEpssTargets{{60u, 60u, 65u}};
                case 3u:  return CpuEpssTargets{{43u, 37u, 30u}};
                default:  return CpuEpssTargets{{100u, 100u, 100u}};
            }
        }
        switch (b) {
            case 1u:  return CpuEpssTargets{{58u, 70u, 72u}}; // dom0 1344@676mV, dom1 2074@800mV, dom2 2304@800mV
            case 2u:  return CpuEpssTargets{{58u, 48u, 53u}}; // dom0 1344@676mV, dom1 1594@704mV, dom2 1766@724mV
            case 3u:  return CpuEpssTargets{{43u, 37u, 30u}}; // dom0 -> idx 6, dom1 -> idx 7 (1402 MHz), dom2 -> idx 5 (1210 MHz)
            default:  return CpuEpssTargets{{100u, 100u, 100u}};
        }
    }

    static inline uint32_t stepSmoothBand(uint32_t cur, int32_t temp, bool perfProfile = false) {
        const int32_t b1Enter = perfProfile ? kSmoothPerfB1Enter : kSmoothB1Enter;
        const int32_t b1Exit  = perfProfile ? kSmoothPerfB1Exit  : kSmoothB1Exit;
        const int32_t b2Enter = perfProfile ? kSmoothPerfB2Enter : kSmoothB2Enter;
        const int32_t b2Exit  = perfProfile ? kSmoothPerfB2Exit  : kSmoothB2Exit;
        const int32_t b3Enter = perfProfile ? kSmoothPerfB3Enter : kSmoothB3Enter;
        const int32_t b3Exit  = perfProfile ? kSmoothPerfB3Exit  : kSmoothB3Exit;
        if (temp >= b3Enter) return 3u;
        if (cur == 3u) return (temp <= b3Exit) ? 2u : 3u;
        if (temp >= b2Enter) return (cur < 2u) ? 2u : cur;
        if (cur == 2u) return (temp <= b2Exit) ? 1u : 2u;
        if (temp >= b1Enter) return (cur < 1u) ? 1u : cur;
        if (cur == 1u) return (temp <= b1Exit) ? 0u : 1u;
        return cur;
    }

    CpuEpssTargets update(const ThermalSample &sample, const ThermalDecision &hardDec,
                          bool perfProfile = false, uint64_t nowMs = kUntimedPoll) {
        const bool tightening = lastPerfProfile && !perfProfile;
        if (hardDec.cpuPct == 0u) {
            lastPerfProfile = perfProfile;
            return CpuEpssTargets{{0u, 0u, 0u}};
        }
        const int32_t cpuTemp = cpuCouple ? sample.socMaxDeci : cpuDomainTempDeci(sample);
        if (sample.validCount > 0u && isValidTempDeci(cpuTemp)) {
            const uint32_t rawBand = stepSmoothBand(band, cpuTemp, perfProfile);
            band = bandDebounce.apply(band, rawBand, nowMs, 4u, tightening);
        }
        lastPerfProfile = perfProfile;
        if (hardDec.cpuPct == kEmergCpuPct) {
            return CpuEpssTargets{{kEmergCpuPct, kEmergCpuPct, kEmergCpuPct}};
        }
        CpuEpssTargets caps = capsForBand(band, perfProfile);
        for (unsigned d = 0; d < 3u; ++d) {
            if (hardDec.cpuPct < caps.pct[d]) caps.pct[d] = hardDec.cpuPct;
        }
        return caps;
    }
};

static inline CpuEpssTargets computeSmartDomainCpuPcts(const SmartCpuGovInput &in,
                                                       const CpuEpssTargets &thermalDomainCaps) {
    CpuEpssTargets out{};
    if (!in.basePct) return out;
    if (thermalDomainCaps.pct[0] == kEmergCpuPct ||
        thermalDomainCaps.pct[1] == kEmergCpuPct ||
        thermalDomainCaps.pct[2] == kEmergCpuPct) {
        out.pct[0] = out.pct[1] = out.pct[2] = kEmergCpuPct;
        return out;
    }
    const uint32_t effPerf = (in.perfPct > 0u) ? in.perfPct : in.basePct;
    const uint32_t effPrime = (in.primePct > 0u && in.primePct < in.basePct) ? in.primePct : in.basePct;
    if (in.idlePct == 0u) {
        out.pct[0] = in.basePct;
        out.pct[1] = effPerf;
        out.pct[2] = effPrime;
    } else {
        const uint32_t effIdle = (in.idlePct < in.basePct) ? in.idlePct : in.basePct;
        const uint32_t rawMid = (in.midPct > 0u) ? in.midPct : 65u;
        uint32_t effMid = (rawMid < in.basePct) ? rawMid : in.basePct;
        if (effMid < effIdle) effMid = effIdle;

        const uint64_t dt = in.activity.dtMs ? in.activity.dtMs : 1ull;
        const uint64_t eRate = (uint64_t(in.activity.eEvents) * 1000ull) / dt;
        const uint64_t pRate = (uint64_t(in.activity.pEvents) * 1000ull) / dt;
        const uint64_t xRate = (uint64_t(in.activity.xEvents) * 1000ull) / dt;

        const bool touchOrDrag = in.touchActive || in.sustainedDrag;
        const bool interactive = touchOrDrag || in.compositorBusy;
        // When real cpuidle busy% is available and only compositorBusy holds (no touch/drag),
        // gate per-cluster boost on actual demand so light screen ticks do not pin idle X4/A720 high.
        const bool compBusyOnlyGated = !touchOrDrag && in.compositorBusy && in.activity.hasBusyPct;

        // dom0 (E-A520, cpu0..2): capped below 800 mV cliff (idx 9 = 1478 MHz @ 65% interactive, idx 8 = 1344 MHz @ 58% background).
        const uint32_t eMaxInteractive = (in.basePct < kDom0InteractiveMaxPct) ? in.basePct : kDom0InteractiveMaxPct;
        const uint32_t eMaxBg = (in.basePct < kDom0BackgroundMaxPct) ? in.basePct : kDom0BackgroundMaxPct;
        const bool eHeavy = in.activity.hasBusyPct ? (in.activity.eBusyPct >= 65u) : (eRate >= 5200ull);
        const bool eMod = in.activity.hasBusyPct ? (in.activity.eBusyPct >= 30u) : (eRate >= 2600ull);
        if (in.sustainedDrag ||
            (in.compositorBusy && (!compBusyOnlyGated || in.activity.eBusyPct >= 25u || in.activity.pBusyPct >= 20u))) {
            out.pct[0] = eMaxInteractive;
        } else if (eHeavy) {
            out.pct[0] = interactive ? eMaxInteractive : eMaxBg;
        } else if (in.touchActive) {
            out.pct[0] = (effMid < eMaxInteractive) ? effMid : eMaxInteractive;
        } else if (eMod || (compBusyOnlyGated && in.activity.eBusyPct >= 15u)) {
            out.pct[0] = (effMid < eMaxBg) ? effMid : eMaxBg;
        } else {
            out.pct[0] = effIdle;
        }

        // dom1 (P-A720, cpu3..6): touch/drag boosts immediately to effPerf; compositor-only
        // waits for >=20% P-core busy (or >=60% E-core overflow); background clamps <= 48% (704 mV).
        const uint32_t pMaxBg = (effPerf < kDom1BackgroundMaxPct) ? effPerf : kDom1BackgroundMaxPct;
        const bool pHeavy = in.activity.hasBusyPct ? (in.activity.pBusyPct >= 55u) : (pRate >= 2600ull);
        const bool pMod = in.activity.hasBusyPct ? (in.activity.pBusyPct >= 25u) : (pRate >= 1000ull);
        if (touchOrDrag || (compBusyOnlyGated && (in.activity.pBusyPct >= 20u || in.activity.eBusyPct >= 60u)) ||
            (in.compositorBusy && !compBusyOnlyGated)) {
            out.pct[1] = effPerf;
        } else if (pHeavy) {
            out.pct[1] = pMaxBg;
        } else if (pMod || (compBusyOnlyGated && in.activity.pBusyPct >= 10u)) {
            out.pct[1] = (effMid < pMaxBg) ? effMid : pMaxBg;
        } else {
            out.pct[1] = effIdle;
        }

        // dom2 (Prime-X4, cpu7): touch/drag boosts immediately to effPrime; compositor-only
        // tracks P-core compositor load (>=20%) or >=15% X4 busy so 120 Hz drags do not thrash X4 down to idlePct.
        const uint32_t bgX = (effPrime < kDom2BackgroundMaxPct) ? effPrime : kDom2BackgroundMaxPct;
        const uint32_t effBgX = (effIdle > bgX) ? (effIdle < effPrime ? effIdle : effPrime) : bgX;
        const bool xHeavy = in.activity.hasBusyPct ? (in.activity.xBusyPct >= 50u) : (xRate >= 320ull);
        const bool xMod = in.activity.hasBusyPct ? (in.activity.xBusyPct >= 20u) : (xRate >= 80ull);
        if (touchOrDrag || (compBusyOnlyGated && (in.activity.xBusyPct >= 15u || in.activity.pBusyPct >= 20u)) ||
            (in.compositorBusy && !compBusyOnlyGated)) {
            out.pct[2] = effPrime;
        } else if (xHeavy || xMod || (compBusyOnlyGated && in.activity.xBusyPct >= 10u)) {
            out.pct[2] = effBgX;
        } else {
            out.pct[2] = (effIdle < 35u) ? effIdle : 35u;
        }
    }

    for (unsigned d = 0; d < 3u; ++d) {
        if (thermalDomainCaps.pct[d] != 0u && thermalDomainCaps.pct[d] < out.pct[d]) {
            out.pct[d] = thermalDomainCaps.pct[d];
        }
    }
    return out;
}

// SM8635 (cliffs) dynamic bus DCVS policy for DDR (MC0) and LLCC (SH1/SH0).
enum class BusTier : uint8_t { Idle = 0, Mid = 1, High = 2 };

struct BusTierParams {
    uint32_t mc0Data;
    uint32_t sh1Data;
    uint32_t sh0Data;
    const char *tag;
};

static inline BusTierParams busParamsForTier(BusTier t) {
    switch (t) {
        case BusTier::Idle:
            return BusTierParams{0x60478824u, 0x20000001u, 0x604791dbu, "I"};
        case BusTier::Mid:
            return BusTierParams{0x612c1724u, 0x20000001u, 0x612c23b7u, "M"};
        case BusTier::High:
        default:
            return BusTierParams{0x62582f6du, 0x20000001u, 0x6258378au, "H"};
    }
}

struct RpmhRailCorners {
    uint32_t cxVlvl;
    uint32_t mxVlvl;
};

static inline RpmhRailCorners rpmhCornersForBusTier(BusTier t) {
    switch (t) {
        case BusTier::Idle:
            return RpmhRailCorners{128u, 192u}; // CX LOW_SVS, MX SVS (keeps UFS/USB/QUP/PCIe headroom)
        case BusTier::Mid:
            return RpmhRailCorners{192u, 192u}; // CX SVS, MX SVS
        case BusTier::High:
        default:
            return RpmhRailCorners{256u, 256u}; // CX NOM, MX NOM
    }
}

// Profile::Performance 1T/MT bus high-demand thresholds (allows a single saturated
// Prime-X4 or P-A720 core to unlock full 60 GB/s DDR/LLCC headroom without waiting for 80%).
static constexpr uint8_t kPerfBusHighPBusyPct = 45u;
static constexpr uint8_t kPerfBusHighXBusyPct = 45u;
static constexpr uint8_t kPerfBusHighPMaxBusyPct = 45u;

static inline void evalBusDemand(bool bootWarmup, bool touchActive, bool sustainedDrag, bool compositorBusy,
                                 const CoreActivityDelta &act, bool &highDemand, bool &midDemand,
                                 bool perfProfile = false) {
    // Raw display swaps (compositorBusy) must not force highDemand 45-60 GB/s CPU bus votes;
    // display scanout votes its own bandwidth via MUYU_BUS_CLIENT_DISPLAY.
    (void)compositorBusy;
    if (act.hasBusyPct) {
        if (perfProfile) {
            highDemand = bootWarmup || sustainedDrag ||
                         (act.pBusyPct >= kPerfBusHighPBusyPct) ||
                         (act.xBusyPct >= kPerfBusHighXBusyPct) ||
                         (act.pMaxBusyPct >= kPerfBusHighPMaxBusyPct);
        } else {
            highDemand = bootWarmup || sustainedDrag ||
                         (act.pBusyPct >= 55u) || (act.xBusyPct >= 65u) || (act.pMaxBusyPct >= 80u);
        }
        midDemand = touchActive || (act.pBusyPct >= 25u) ||
                    (act.eBusyPct >= 55u) || (act.xBusyPct >= 25u);
        return;
    }
    const uint64_t dt = act.dtMs ? act.dtMs : 1ull;
    const uint64_t eRate = (uint64_t(act.eEvents) * 1000ull) / dt;
    const uint64_t pRate = (uint64_t(act.pEvents) * 1000ull) / dt;
    const uint64_t xRate = (uint64_t(act.xEvents) * 1000ull) / dt;
    highDemand = bootWarmup || sustainedDrag || (pRate >= 2600ull);
    midDemand = touchActive || (pRate >= 1000ull) || (eRate >= 2600ull) || (xRate >= 80ull);
}

struct BusDcvsState {
    BusTier tier = BusTier::High;
    uint64_t lastHighMs = 0;
    uint64_t lastMidMs = 0;
    static constexpr uint64_t kHighHoldMs = 1500ull;
    static constexpr uint64_t kMidHoldMs = 3000ull;

    bool update(uint64_t nowMs, bool highDemand, bool midDemand) {
        const BusTier prev = tier;
        if (highDemand) {
            lastHighMs = nowMs;
            lastMidMs = nowMs;
            tier = BusTier::High;
        } else if (midDemand) {
            lastMidMs = nowMs;
            if (tier == BusTier::Idle) {
                tier = BusTier::Mid;
            } else if (tier == BusTier::High && nowMs >= lastHighMs && (nowMs - lastHighMs) >= kHighHoldMs) {
                tier = BusTier::Mid;
            }
        } else {
            if (tier == BusTier::High && nowMs >= lastHighMs && (nowMs - lastHighMs) >= kHighHoldMs) {
                tier = BusTier::Mid;
            }
            if (tier == BusTier::Mid && nowMs >= lastMidMs && (nowMs - lastMidMs) >= kMidHoldMs) {
                tier = BusTier::Idle;
            }
        }
        return tier != prev;
    }
};

// Portable sleep-set vote builder for RPMh DRV-2 bus/rail release (Lock 5).
// Matches kernel PIANO_RPMH_STATE_* (0=ACTIVE, 1=WAKE, 2=SLEEP).
static constexpr uint32_t kRpmhStateActive = 0u;
static constexpr uint32_t kRpmhStateWake = 1u;
static constexpr uint32_t kRpmhStateSleep = 2u;

static constexpr uint32_t kBcmMc0Addr = 0x50000u;
static constexpr uint32_t kBcmSh0Addr = 0x50004u;
static constexpr uint32_t kBcmSh1Addr = 0x50008u;

struct RpmhSleepVote {
    uint32_t addr;
    uint32_t data;
    uint32_t wait;
};

static inline uint32_t buildBusSleepReleaseVotes(bool withRails, uint32_t cxAddr, uint32_t mxAddr,
                                                 RpmhSleepVote out[5]) {
    if (!out) return 0u;
    out[0] = RpmhSleepVote{kBcmMc0Addr, 0u, 1u};
    out[1] = RpmhSleepVote{kBcmSh1Addr, 0u, 0u};
    out[2] = RpmhSleepVote{kBcmSh0Addr, 0u, 1u};
    if (withRails && cxAddr != 0u && mxAddr != 0u) {
        out[3] = RpmhSleepVote{cxAddr, 0u, 1u};
        out[4] = RpmhSleepVote{mxAddr, 0u, 1u};
        return 5u;
    }
    return 3u;
}

// Serialized by gMm0Lock. A stale dark sample must not release the
// bandwidth between DPU restart and GOP publishing the first visible frame.
struct ScanoutFloor {
    uint64_t untilMs = 0;
    uint64_t avg = 0, peak = 0;

    void arm(uint64_t now, uint64_t a, uint64_t p, bool blankedScanout = false) {
        // A blanked LCD can still be reading DDR for the entire display-only
        // interval. A show request replaces this hold with a short wake floor.
        untilMs = blankedScanout ? UINT64_MAX : now + 2000u;
        avg = a;
        peak = p;
    }

    void constrain(uint64_t now, uint64_t &a, uint64_t &p) const {
        if (now >= untilMs) return;
        if (a < avg) a = avg;
        if (p < peak) p = peak;
    }
};

// Compute effective MM0 display bandwidth demand (bytes/sec) from display bus-arbiter
// vote and any active mode-switch floor (e.g. 144 Hz). Releases to (0, 0) -> 0x40000000 on panel dark.
static inline void computeDisplayMm0TargetBps(bool dark, uint64_t dispAvgKbps, uint64_t dispPeakKbps,
                                              uint64_t modeFloorAvgBps, uint64_t modeFloorPeakBps,
                                              uint64_t &avgBpsOut, uint64_t &peakBpsOut) {
    if (dark) {
        avgBpsOut = 0ull;
        peakBpsOut = 0ull;
        return;
    }
    const uint64_t dispAvgBps = (dispAvgKbps > UINT64_MAX / 1000ull) ? UINT64_MAX : (dispAvgKbps * 1000ull);
    uint64_t dispPeakEffKbps = dispPeakKbps;
    if (dispAvgKbps > 0ull) {
        const uint64_t minPeakKbps = (dispAvgKbps > (UINT64_MAX - 1ull) / 3ull)
            ? UINT64_MAX : ((dispAvgKbps * 3ull + 1ull) / 2ull);
        if (dispPeakEffKbps < minPeakKbps)
            dispPeakEffKbps = minPeakKbps;
    }
    const uint64_t dispPeakBps = (dispPeakEffKbps > UINT64_MAX / 1000ull)
        ? UINT64_MAX : (dispPeakEffKbps * 1000ull);
    avgBpsOut = (dispAvgBps >= modeFloorAvgBps) ? dispAvgBps : modeFloorAvgBps;
    peakBpsOut = (dispPeakBps >= modeFloorPeakBps) ? dispPeakBps : modeFloorPeakBps;
    if (avgBpsOut > 0ull && peakBpsOut < avgBpsOut)
        peakBpsOut = avgBpsOut;
}

// Thermal-charge coordination hysteresis state machine (muyu-thermal-charge=1 default ON).
// Throttles charging to 1500 mA when plugged in and (SoC >= 68.0 C || battery >= 40.0 C).
// Restores uncapped (0 mA) only when unplugged or when (SoC <= 63.0 C && battery <= 37.0 C).
struct ThermalChargeState {
    static constexpr int32_t kEnterSocDeci = 680;      // 68.0 C
    static constexpr int32_t kEnterBatteryDeci = 400;  // 40.0 C
    static constexpr int32_t kExitSocDeci = 630;       // 63.0 C
    static constexpr int32_t kExitBatteryDeci = 370;   // 37.0 C
    static constexpr uint32_t kThrottledCapMa = 1500u;
    static constexpr uint32_t kUncappedMa = 0u;

    bool throttled = false;

    bool evaluate(bool enabled, bool powerValid, bool ac, int32_t socMaxDeci, int32_t batteryDeci,
                  uint32_t &desiredCapMa) const {
        if (!enabled || !powerValid || !ac) {
            desiredCapMa = kUncappedMa;
            return throttled;
        }
        const bool socValid = isValidTempDeci(socMaxDeci);
        const bool batValid = isValidTempDeci(batteryDeci);
        if (!throttled) {
            const bool hot = (socValid && socMaxDeci >= kEnterSocDeci) ||
                             (batValid && batteryDeci >= kEnterBatteryDeci);
            if (hot) {
                desiredCapMa = kThrottledCapMa;
                return true;
            }
            desiredCapMa = kUncappedMa;
            return false;
        }
        // Keep throttle latched if both sensors disappear while hot.
        if (!socValid && !batValid) {
            desiredCapMa = kThrottledCapMa;
            return false;
        }
        const bool socCool = !socValid || socMaxDeci <= kExitSocDeci;
        const bool batCool = !batValid || batteryDeci <= kExitBatteryDeci;
        if (socCool && batCool) {
            desiredCapMa = kUncappedMa;
            return true;
        }
        desiredCapMa = kThrottledCapMa;
        return false;
    }

    void commit(uint32_t appliedCapMa) {
        throttled = (appliedCapMa == kThrottledCapMa);
    }
};

} // namespace muyu_thermal
