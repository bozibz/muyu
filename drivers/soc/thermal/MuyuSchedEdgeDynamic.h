// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding helper mapping MuyuThermal power profiles and thermal/dark
// state onto SM8635 dynamic sched_edge CLPC-like spill-weight profiles.
#pragma once

#include <stdint.h>

namespace muyu_sched_edge {

// Must match SCHED_EDGE_MCORE_PROFILE_* in osfmk/kern/sched_edge_mcore_policy.h.
enum class EdgeProfile : uint32_t {
    Balanced    = 0u, // Exact static v-z68d defaults (rollback target for armcpu-edge-dynamic=0)
    Low         = 1u, // Discourage E->M/P spill; block UT/BG E->M; raise M->P above M->E
    Performance = 2u, // Responsive M->P (w=12) for 4-5T bursts; keep UT/BG barred from X4
};

enum class ThermalProfile : uint8_t {
    Unknown = 0,
    Park,
    Low,
    Battery,
    AC,
    Performance,
};

inline constexpr const char *profileName(uint32_t profile) {
    switch (profile) {
        case uint32_t(EdgeProfile::Balanced):    return "balanced";
        case uint32_t(EdgeProfile::Low):         return "low";
        case uint32_t(EdgeProfile::Performance): return "performance";
        default:                                 return "unknown";
    }
}

// Mirrors osfmk/kern/sched_edge_mcore_policy.h buckets & pset types.
inline constexpr uint32_t kBucketFixpri = 0u;
inline constexpr uint32_t kBucketFg     = 1u;
inline constexpr uint32_t kBucketIn     = 2u;
inline constexpr uint32_t kBucketDf     = 3u;
inline constexpr uint32_t kBucketUt     = 4u;
inline constexpr uint32_t kBucketBg     = 5u;
inline constexpr uint32_t kBucketMax    = 6u;

inline constexpr uint32_t kPsetE = 0u;
inline constexpr uint32_t kPsetP = 1u;
inline constexpr uint32_t kPsetM = 2u;

struct EdgeParams {
    uint32_t weight = 0u;
    bool migrationAllowed = false;
    bool stealAllowed = false;
};

// Mirrors sched_edge_mcore_edge_params_for_profile() in
// kernel/patches/xnu-12377.121.6/local/muyu-sm8635-sched-edge-dynamic.patch.
inline constexpr EdgeParams edgeParamsForProfile(EdgeProfile profile,
                                                 uint32_t srcType,
                                                 uint32_t dstType,
                                                 uint32_t bucket) {
    if (srcType == dstType) {
        return {0u, true, true};
    }
    if (profile == EdgeProfile::Low) {
        if (srcType == kPsetP && dstType == kPsetM) return {16u, true, true};
        if (srcType == kPsetM && dstType == kPsetE) return {32u, true, true};
        if (srcType == kPsetP && dstType == kPsetE) return {48u, true, true};
        if (bucket <= kBucketDf) {
            if (srcType == kPsetM && dstType == kPsetP) return {56u, true, true};
            if (srcType == kPsetE && dstType == kPsetM) return {96u, true, true};
            if (srcType == kPsetE && dstType == kPsetP) return {120u, true, true};
        }
        return {0u, false, false};
    }
    if (profile == EdgeProfile::Performance) {
        if (srcType == kPsetP && dstType == kPsetM) return {12u, true, true};
        if (srcType == kPsetM && dstType == kPsetE) return {64u, true, true};
        if (srcType == kPsetP && dstType == kPsetE) return {80u, true, true};
        if (srcType == kPsetE && dstType == kPsetM) return {48u, true, true};
        if (bucket <= kBucketDf) {
            if (srcType == kPsetM && dstType == kPsetP) return {12u, true, true};
            if (srcType == kPsetE && dstType == kPsetP) return {64u, true, true};
        }
        return {0u, false, false};
    }
    // EdgeProfile::Balanced (exact static v-z68d defaults)
    if (srcType == kPsetP && dstType == kPsetM) return {16u, true, true};
    if (srcType == kPsetM && dstType == kPsetE) return {48u, true, true};
    if (srcType == kPsetP && dstType == kPsetE) return {64u, true, true};
    if (srcType == kPsetE && dstType == kPsetM) return {64u, true, true};
    if (bucket <= kBucketDf) {
        if (srcType == kPsetM && dstType == kPsetP) return {24u, true, true};
        if (srcType == kPsetE && dstType == kPsetP) return {80u, true, true};
    }
    return {0u, false, false};
}

// Select the target sched_edge profile from MuyuThermal's active power profile,
// panel-dark park state, thermal throttling stage (0..4), and armcpu-edge-dynamic gate.
inline constexpr EdgeProfile selectProfile(ThermalProfile mode,
                                           bool darkPark,
                                           uint32_t thermalStage,
                                           bool dynamicEnabled) {
    if (!dynamicEnabled)
        return EdgeProfile::Balanced;
    if (darkPark || mode == ThermalProfile::Park || mode == ThermalProfile::Low || thermalStage >= 3u)
        return EdgeProfile::Low;
    if (mode == ThermalProfile::Performance && thermalStage < 2u)
        return EdgeProfile::Performance;
    return EdgeProfile::Balanced;
}

// Deduplicating controller so steady-state thermal ticks perform zero kernel calls.
struct Controller {
    bool initialized = false;
    EdgeProfile lastApplied = EdgeProfile::Balanced;
    uint64_t transitions = 0;

    void reset() {
        initialized = false;
        lastApplied = EdgeProfile::Balanced;
    }

    void invalidate() {
        initialized = false;
    }

    template <typename ApplyFn>
    bool sync(ThermalProfile mode,
              bool darkPark,
              uint32_t thermalStage,
              bool dynamicEnabled,
              ApplyFn &&applyFn) {
        const EdgeProfile desired = selectProfile(mode, darkPark, thermalStage, dynamicEnabled);
        if (initialized && desired == lastApplied)
            return false;
        if (applyFn(uint32_t(desired))) {
            lastApplied = desired;
            initialized = true;
            ++transitions;
            return true;
        }
        return false;
    }
};

} // namespace muyu_sched_edge
