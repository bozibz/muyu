// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS thermal pressure dispatcher contract (AppleSMCSensorDispatcher / mTPL)
// and IOPM thermal warning/overtemp state machine for Xiaomi Pad 7 Pro (muyu, SM8635).
// Pure freestanding C++20 header: no IOKit dependencies, zero heap allocations.
#pragma once

#include <stdint.h>

namespace muyu_thermal::pressure {

// AppleSMCSensorDispatcherUserClient wire constants (macOS 27.3 thermalmonitord contract).
static constexpr uint32_t kSelCount = 0u;
static constexpr uint32_t kSelKeys = 1u;
static constexpr uint32_t kSelValues = 2u;
static constexpr uint32_t kSelWrite = 3u;
static constexpr uint32_t kSelectors = 4u;
static constexpr uint32_t kSlots = 15u;
static constexpr uint32_t kArrayBytes = 4u * kSlots;  // 60 bytes
static constexpr uint32_t kWriteBytes = 88u;          // 1 count byte + pad + up to 5 x 16B pairs
static constexpr uint32_t kWritePairs = 5u;
static constexpr uint32_t kKeyCount = 1u;
static constexpr uint32_t kKeyMtpl = 0x6d54504cu;     // 'mTPL'
static constexpr const char *kEntitlement = "com.apple.private.smcsensor.user-access";
static constexpr const char *kDispatcherClass = "AppleSMCSensorDispatcher";
static constexpr const char *kUserClientClass = "AppleSMCSensorDispatcherUserClient";

// OSThermalPressureLevel (libkern/OSThermalNotification.h).
enum Level : uint32_t {
    kNominal = 0u,
    kModerate = 1u,
    kHeavy = 2u,
    kTrapping = 3u,
    kSleeping = 4u,
};

// IOPM.h kIOPMThermalLevel* values for kIOPMThermalLevelWarningKey.
static constexpr uint32_t kIopmNormal = 0u;
static constexpr uint32_t kIopmWarning = 100u;
static constexpr uint32_t kIopmTrap = 110u;

// Sustained critical overtemp thresholds (deci-Celsius) and dwell/clear hold timers (ms).
static constexpr int32_t kSocCritEnterDeci = 1080;    // 108.0 C
static constexpr int32_t kSocCritExitDeci = 1050;     // 105.0 C
static constexpr int32_t kBattCritEnterDeci = 520;    //  52.0 C
static constexpr int32_t kBattCritExitDeci = 500;     //  50.0 C
static constexpr uint64_t kCritHoldMs = 3000ULL;      // 3 s sustained critical before Sleeping
static constexpr uint64_t kIopmClearHoldMs = 10000ULL; // 10 s hold before clearing IOPM warning

static constexpr int32_t kInvalidDeci = -2049;

static inline bool isValidTemp(int32_t deci)
{
    return deci != kInvalidDeci && deci > -2000;
}

static inline const char *levelName(uint32_t level)
{
    switch (level) {
        case kNominal:  return "nominal";
        case kModerate: return "moderate";
        case kHeavy:    return "heavy";
        case kTrapping: return "trapping";
        case kSleeping: return "sleeping";
        default:        return "?";
    }
}

static inline void fillKeys(uint32_t out[kSlots])
{
    if (!out) return;
    for (uint32_t i = 0; i < kSlots; ++i) out[i] = 0u;
    out[0] = kKeyMtpl;
}

static inline void fillValues(uint32_t out[kSlots], uint32_t level)
{
    if (!out) return;
    for (uint32_t i = 0; i < kSlots; ++i) out[i] = 0u;
    out[0] = level;
}

// Map MuyuThermal hard stage / smooth band / sensor loss / critical sleeping state
// to macOS OSThermalPressureLevel (0..4).
// Single-sample spikes never jump directly to Sleeping (4); sustained critical hold does.
static inline uint32_t levelFromThermal(uint32_t stage, uint32_t band, bool missingHot, bool critSleeping)
{
    if (critSleeping) return kSleeping;
    if (missingHot || stage >= 3u) return kTrapping;
    if (stage == 2u) return kHeavy;
    if (stage == 1u || band >= 2u) return kModerate;
    return kNominal;
}

// Map OSThermalPressureLevel to IOPM kIOPMThermalLevelWarningKey values.
// Nominal/Moderate/Heavy remain kIopmNormal (0) so quiet mTPL + CPU/GPU derating run
// without triggering ThermalTrap popups; Trapping/Sleeping escalate to Warning/Trap.
static inline uint32_t iopmWarningValue(uint32_t level)
{
    switch (level) {
        case kTrapping: return kIopmWarning;
        case kSleeping: return kIopmTrap;
        default:        return kIopmNormal;
    }
}

// Sustained critical overtemp detector for admitting OSThermalPressureLevel::kSleeping
// and emitting kIOPMOverTemp.
struct CritOverTempGuard {
    bool critActive = false;
    bool sleeping = false;
    uint64_t critSinceMs = 0ULL;

    void reset()
    {
        critActive = false;
        sleeping = false;
        critSinceMs = 0ULL;
    }

    bool step(int32_t socMaxDeci, int32_t battDeci, uint64_t nowMs)
    {
        const bool socValid = isValidTemp(socMaxDeci);
        const bool battValid = isValidTemp(battDeci);
        const bool socCrit = socValid && socMaxDeci >= kSocCritEnterDeci;
        const bool battCrit = battValid && battDeci >= kBattCritEnterDeci;
        const bool socSafe = !socValid || socMaxDeci < kSocCritExitDeci;
        const bool battSafe = !battValid || battDeci < kBattCritExitDeci;

        if (socCrit || battCrit) {
            if (!critActive) {
                critActive = true;
                critSinceMs = nowMs;
            } else if (nowMs >= critSinceMs && (nowMs - critSinceMs) >= kCritHoldMs) {
                sleeping = true;
            }
        } else if (!sleeping) {
            critActive = false;
            critSinceMs = 0ULL;
        } else if (socSafe && battSafe && (socValid || battValid)) {
            sleeping = false;
            critActive = false;
            critSinceMs = 0ULL;
        }
        return sleeping;
    }
};

// Transition-only gate for kIOPMThermalLevelWarningKey with 10 s clear hold
// plus edge-triggered kIOPMOverTemp emission.
struct IopmWarningGate {
    int32_t notifiedVal = -1;
    bool clearPending = false;
    uint64_t clearSinceMs = 0ULL;
    bool overTempSent = false;

    void reset()
    {
        notifiedVal = -1;
        clearPending = false;
        clearSinceMs = 0ULL;
        overTempSent = false;
    }

    struct Decision {
        bool emitWarning = false;
        uint32_t warningValue = 0u;
        bool emitOverTemp = false;
    };

    Decision step(uint32_t level, uint64_t nowMs)
    {
        Decision d{};
        const uint32_t raw = iopmWarningValue(level);
        uint32_t effective = raw;
        if (raw > 0u) {
            clearPending = false;
            clearSinceMs = 0ULL;
        } else if (notifiedVal > 0) {
            if (!clearPending) {
                clearPending = true;
                clearSinceMs = nowMs;
                effective = static_cast<uint32_t>(notifiedVal);
            } else if (nowMs >= clearSinceMs && (nowMs - clearSinceMs) >= kIopmClearHoldMs) {
                clearPending = false;
                clearSinceMs = 0ULL;
                effective = 0u;
            } else {
                effective = static_cast<uint32_t>(notifiedVal);
            }
        } else {
            clearPending = false;
            clearSinceMs = 0ULL;
        }

        if (static_cast<int32_t>(effective) != notifiedVal) {
            notifiedVal = static_cast<int32_t>(effective);
            d.emitWarning = true;
            d.warningValue = effective;
        }

        if (level == kSleeping) {
            if (!overTempSent) {
                overTempSent = true;
                d.emitOverTemp = true;
            }
        } else {
            overTempSent = false;
        }
        return d;
    }

    void rollbackWarning(int32_t prevVal)
    {
        notifiedVal = prevVal;
    }
};

// Usage counters & write validator for AppleSMCSensorDispatcherUserClient.
struct DispatcherUse {
    static constexpr uint32_t kMaxClients = 4u;
    static constexpr uint32_t kMaxWritten = 4u;

    uint32_t opens = 0u;
    uint32_t refused = 0u;
    uint32_t closes = 0u;
    struct Client {
        int32_t pid = 0;
        uint32_t reads = 0u;
    } client[kMaxClients]{};
    uint32_t otherReads = 0u;
    uint32_t counts = 0u;
    uint32_t lists = 0u;
    uint32_t writes = 0u;
    uint32_t writeKeys = 0u;
    uint32_t badWrites = 0u;
    uint32_t written[kMaxWritten]{};
    uint32_t unsupported = 0u;
    uint32_t lastUnsupported = 0u;

    void recordRead(int32_t pid)
    {
        for (uint32_t i = 0; i < kMaxClients; ++i) {
            if (client[i].reads && client[i].pid != pid) continue;
            client[i].pid = pid;
            ++client[i].reads;
            return;
        }
        ++otherReads;
    }

    bool recordWrite(const uint8_t *request, uint32_t length)
    {
        ++writes;
        if (!request || length < kWriteBytes) {
            ++badWrites;
            return false;
        }
        const uint32_t pairs = request[0];
        if (pairs > kWritePairs) {
            ++badWrites;
            return false;
        }
        for (uint32_t p = 0; p < pairs; ++p) {
            const uint8_t *at = request + 8u + 16u * p;
            const uint32_t key = static_cast<uint32_t>(at[0]) |
                                 (static_cast<uint32_t>(at[1]) << 8) |
                                 (static_cast<uint32_t>(at[2]) << 16) |
                                 (static_cast<uint32_t>(at[3]) << 24);
            ++writeKeys;
            bool known = false;
            for (uint32_t i = 0; i < kMaxWritten; ++i) {
                if (written[i] == key) known = true;
            }
            if (known) continue;
            for (uint32_t i = kMaxWritten - 1u; i > 0u; --i) written[i] = written[i - 1u];
            written[0] = key;
        }
        return true;
    }
};

// Opt-in scheduler policy gate for keeping UTILITY/BACKGROUND thread groups off Prime-X4
// via XNU's sched_perfcontrol_inherit_recommendation_from_tg(UTILITY/BACKGROUND, false).
// When desired == 0 and never applied, leaves XNU's boot default untouched (zero side effects).
struct BgOffPrimePolicy {
    int applied = -1;  // -1 = unapplied, 0 = inherit=true (off), 1 = inherit=false (confined)

    void reset() { applied = -1; }

    bool evaluate(int desired, bool *inheritOut)
    {
        const int norm = (desired != 0) ? 1 : 0;
        if (applied < 0 && norm == 0) {
            applied = 0;
            return false;
        }
        if (norm == applied) return false;
        applied = norm;
        if (inheritOut) *inheritOut = (norm == 0);
        return true;
    }
};

// Non-trapping IOPM Thermal_Level_Warning values (0/5/10) aligned with
// yzddmr6/onepluspad-2pro-macos ThermalEnvelope.h: informs powerd/IOPMrootDomain
// without triggering ThermalTrap popups (100/110) when muyu-thermal-level=0.
static inline uint32_t iopmPassiveWarningLevel(uint32_t thermalState)
{
    switch (thermalState) {
        case 0u:  return 0u;   // Nominal
        case 1u:  return 5u;   // Fair
        case 2u:  return 5u;   // Serious
        default:  return 10u;  // Critical
    }
}

// Transition-only gate for passive Thermal_Level_Warning (0/5/10).
struct IopmPassiveWarningGate {
    int32_t publishedVal = -1;

    void reset() { publishedVal = -1; }

    bool shouldEmit(uint32_t thermalState, uint32_t *warnOut) const
    {
        const uint32_t next = iopmPassiveWarningLevel(thermalState);
        if (warnOut) *warnOut = next;
        return static_cast<int32_t>(next) != publishedVal;
    }

    void commit(uint32_t warnVal)
    {
        publishedVal = static_cast<int32_t>(warnVal);
    }
};

// kIOPMCPUPowerLimitProcessorSpeedKey: rounded percentage (1..100) of domain max kHz.
static constexpr uint32_t cpuSpeedLimitPercent(uint32_t ceilingKhz, uint32_t maxKhz)
{
    if (!maxKhz || ceilingKhz >= maxKhz) return 100u;
    const uint32_t pct = static_cast<uint32_t>((uint64_t(ceilingKhz) * 100ull + maxKhz / 2ull) / maxKhz);
    return pct ? pct : 1u;
}

// Fallback CPU speed limit percent when EPSS LUT kHz are not yet probed.
static inline uint32_t domainSpeedLimitFromPct(const uint32_t domainPct[3], bool missingHot, bool emergency)
{
    if (missingHot || emergency) return 15u;
    uint32_t minPct = 100u;
    for (unsigned d = 0; d < 3u; ++d) {
        if (domainPct[d] == 0u) continue;
        const uint32_t clamped = domainPct[d] > 100u ? 100u : domainPct[d];
        if (clamped < minPct) minPct = clamped;
    }
    return minPct ? minPct : 1u;
}

// Transition-only deduplication gate for IOPMrootDomain kIOPMCPUPowerLimitsKey
// (CPU_Speed_Limit / CPU_Available_CPUs / CPU_Scheduler_Limit).
struct IopmCpuLimitsGate {
    bool published = false;
    uint32_t lastSpeedPct = 0u;
    uint32_t lastCpuCount = 0u;
    uint32_t lastThermalState = 0u;

    void reset()
    {
        published = false;
        lastSpeedPct = 0u;
        lastCpuCount = 0u;
        lastThermalState = 0u;
    }

    bool shouldEmit(uint32_t speedPct, uint32_t cpuCount, uint32_t thermalState) const
    {
        return !published ||
               speedPct != lastSpeedPct ||
               cpuCount != lastCpuCount ||
               thermalState != lastThermalState;
    }

    void commit(uint32_t speedPct, uint32_t cpuCount, uint32_t thermalState)
    {
        published = true;
        lastSpeedPct = speedPct;
        lastCpuCount = cpuCount;
        lastThermalState = thermalState;
    }
};

}  // namespace muyu_thermal::pressure
