// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room SM8635 (cliffs / muyu) independent L3 EPSS frequency scaling policy
// and hardware LUT parser for MuyuThermal.
//
// Live-verified SM8635 Android FDT hardware truth (qcom_l3_dcvs_hw: l3):
//   - compatible = "qcom,dcvs-hw", qcom,dcvs-hw-type = <0x02>, qcom,bus-width = <0x20>
//   - l3-base    = 0x17d90000, size = 0x4000
//   - l3tbl-base = 0x17d90100, size = 0xa0 (up to 40 x 32-bit LUT entries;
//                  freq_khz = (entry & 0x3ff) * 19200, zero/duplicate sentinel)
//   - l3_dcvs_sp = offset 0x90 (0x17d90090): shared vote register (write LUT idx 0..N-1)
//
// Pure freestanding C++ header (no IOKit/kernel headers, zero heap allocations,
// zero floating point) so host ASan/UBSan tests exercise the exact kernel code.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace muyu_l3 {

static constexpr uint64_t kBasePhys = 0x17d90000ull;
static constexpr uint32_t kMapBytes = 0x4000u;
static constexpr uint32_t kVoteOffset = 0x090u;
static constexpr uint32_t kLutOffset = 0x100u;
static constexpr uint32_t kLutBytes = 0x0a0u;
static constexpr uint32_t kMaxLutEntries = 40u;
static constexpr uint32_t kMinLutEntries = 2u;
static constexpr uint32_t kLutLvalMask = 0x3ffu;
static constexpr uint32_t kXoKhz = 19200u;
static constexpr uint32_t kMaxPlausibleKhz = 5000000u; // 5.0 GHz sanity ceiling

// Fast-ramp thresholds for Balanced/Battery when P-cluster or Prime-X4 is active.
static constexpr uint8_t kPxActivePBusyPct = 20u;
static constexpr uint8_t kPxActivePMaxBusyPct = 50u;
static constexpr uint8_t kPxActiveXBusyPct = 15u;
static constexpr uint32_t kPxRampRatioPermille = 650u;
static constexpr uint32_t kCompositorFloorPermille = 500u;
static constexpr uint32_t kLowProfileCapPct = 50u;

// Demand-driven Performance-profile thresholds:
// - Idle/light load (CPU busy < 25% and GPU boost < 25%) never pins L3 to 1594 MHz on ddrIdx >= 6
//   or tiny gpu_kbps > 0 votes; quiet idle (< 12% busy, no GPU load) drops to OPP0 (365 MHz).
// - Active burst (P/X >= 40% busy, single P-core >= 40%, DDR OPP idx >= 6 with CPU/GPU >= 25%,
//   substantial GPU load >= 25%, or interactive/storage boost) ramps to top thermally-allowed LUT.
static constexpr uint8_t kQuietIdleMaxBusyPct = 12u;
static constexpr uint8_t kPerfLightMaxBusyPct = 25u;
static constexpr uint8_t kPerfBurstPBusyPct = 40u;
static constexpr uint8_t kPerfBurstXBusyPct = 40u;
static constexpr uint8_t kPerfBurstPMaxBusyPct = 40u;
static constexpr uint32_t kPerfBurstDdrIdx = 6u;
static constexpr uint32_t kPerfBurstDdrPermille = 750u;
static constexpr uint32_t kPerfBurstGpuPermille = 250u;
static constexpr uint32_t kPerfBurstRatioPermille = 650u;
static constexpr uint32_t kPerfCompositorFloorPermille = 300u;

// Thermal ceiling percentages (applied after demand calculation, overriding Performance/boost).
// SmoothBand=1 keeps L3 uncapped (100%) so light CPU thermal tapering does not starve L3/memory;
// L3 begins tapering at SmoothBand >= 2 or hard ThermalGuardState stage >= 1.
static constexpr uint32_t kThermalBand1CapPct = 100u;
static constexpr uint32_t kThermalWarmCapPct = 65u;
static constexpr uint32_t kThermalHotCapPct = 40u;

enum class Profile : uint8_t {
    Balanced = 0,
    Performance = 1,
    Battery = 2,
    Low = 3,
    Park = 4,
};

static inline uint32_t khzToMhz(uint32_t khz) {
    return khz ? ((khz + 500u) / 1000u) : 0u;
}

static inline uint32_t clampPermille(uint32_t permille) {
    return permille > 1000u ? 1000u : permille;
}

static inline uint32_t ratioPermille(uint32_t cur, uint32_t maxVal) {
    if (maxVal == 0u || cur == 0u) return 0u;
    if (cur >= maxVal) return 1000u;
    return static_cast<uint32_t>((uint64_t(cur) * 1000ull) / uint64_t(maxVal));
}

struct Lut {
    uint32_t freqKhz[kMaxLutEntries] = {};
    uint16_t lval[kMaxLutEntries] = {};
    uint32_t count = 0u;
    bool valid = false;

    uint32_t minKhz() const { return (valid && count > 0u) ? freqKhz[0] : 0u; }
    uint32_t maxKhz() const { return (valid && count > 0u) ? freqKhz[count - 1u] : 0u; }
    uint32_t minMhz() const { return khzToMhz(minKhz()); }
    uint32_t maxMhz() const { return khzToMhz(maxKhz()); }

    uint32_t freqKhzAt(uint32_t idx) const {
        if (!valid || count == 0u) return 0u;
        return freqKhz[idx < count ? idx : (count - 1u)];
    }

    uint32_t freqMhzAt(uint32_t idx) const {
        return khzToMhz(freqKhzAt(idx));
    }
};

// Parse SM8635 L3 EPSS LUT at offset 0x100 (up to 40 x 32-bit entries).
// Fails closed (valid=false, count=0) on empty LUT, single-entry LUT, dead MMIO (0xffffffff),
// implausible frequencies (> 5 GHz), or non-monotonic decreasing entries.
template <typename ReadOffsetFn>
static inline Lut parseLut(ReadOffsetFn &&readOffset32) {
    Lut out{};
    uint32_t prevKhz = 0u;
    for (uint32_t i = 0u; i < kMaxLutEntries; ++i) {
        const uint32_t raw = readOffset32(kLutOffset + 4u * i);
        if (raw == 0xffffffffu) {
            return Lut{};
        }
        const uint32_t lv = raw & kLutLvalMask;
        if (lv == 0u) {
            break;
        }
        const uint32_t khz = lv * kXoKhz;
        if (khz > kMaxPlausibleKhz) {
            return Lut{};
        }
        if (out.count > 0u) {
            if (khz == prevKhz) {
                break; // standard Qualcomm EPSS duplicate sentinel
            }
            if (khz < prevKhz) {
                return Lut{}; // non-monotonic LUT -> fail closed
            }
        }
        out.lval[out.count] = static_cast<uint16_t>(lv);
        out.freqKhz[out.count] = khz;
        prevKhz = khz;
        ++out.count;
    }
    if (out.count < kMinLutEntries) {
        return Lut{};
    }
    out.valid = true;
    return out;
}

static inline Lut parseLutWords(const uint32_t *words, size_t wordCount) {
    if (!words || wordCount == 0u) return Lut{};
    return parseLut([words, wordCount](uint32_t byteOff) -> uint32_t {
        if (byteOff < kLutOffset) return 0u;
        const size_t idx = size_t(byteOff - kLutOffset) / 4u;
        return idx < wordCount ? words[idx] : 0u;
    });
}

struct DemandInput {
    Profile profile = Profile::Balanced;
    bool darkPark = false;
    bool systemSleeping = false;
    bool missingHot = false;
    uint32_t thermalStage = 0u;     // ThermalGuardState::stage (0..3)
    uint32_t smoothBand = 0u;       // SmoothThermalState::band (0..3)

    // Per-cluster frequency ratios in permille (0..1000).
    uint32_t eRatioPermille = 0u;   // dom0 (E-A520)
    uint32_t pRatioPermille = 0u;   // dom1 (P-A720)
    uint32_t xRatioPermille = 0u;   // dom2 (Prime-X4)

    // True cpuidle cluster busy % (0..100) when available.
    bool hasBusyPct = false;
    uint8_t eBusyPct = 0u;
    uint8_t pBusyPct = 0u;
    uint8_t xBusyPct = 0u;
    uint8_t pMaxBusyPct = 0u;       // peak single-core busy % across P-cluster (cpu3..6)

    // Interactive / boost / bus / GPU demand signals.
    bool boostActive = false;       // touch, sustained drag, input boost, storage boost
    bool compositorBusy = false;    // active display/compositor frame demand
    uint32_t ddrRatioPermille = 0u; // DDR OPP ratio (0..1000)
    uint32_t gpuBoostPermille = 0u; // GPU bandwidth/activity boost contribution (0..1000)
    uint32_t ddrIdx = 0u;           // DDR arbiter OPP index (0..8 on SM8635)
    bool hasDdrIdx = false;         // true when ddrIdx comes from live bus arbiter
    bool gpuActive = false;         // true when GPU has active workload/bandwidth vote
};

// Maximum allowed L3 LUT index under current thermal guard stage and smooth band.
static inline uint32_t thermalCapIndex(uint32_t lutCount, bool missingHot,
                                       uint32_t thermalStage, uint32_t smoothBand) {
    if (lutCount < kMinLutEntries) return 0u;
    if (missingHot || thermalStage >= 3u) return 0u;
    const uint32_t maxIdx = lutCount - 1u;
    uint32_t capPct = 100u;
    if (thermalStage == 2u || smoothBand >= 3u) {
        capPct = kThermalHotCapPct;
    } else if (thermalStage == 1u || smoothBand == 2u) {
        capPct = kThermalWarmCapPct;
    } else if (smoothBand == 1u) {
        capPct = kThermalBand1CapPct;
    }
    if (capPct >= 100u) return maxIdx;
    return (maxIdx * capPct) / 100u;
}

// Compute desired L3 LUT index (0..lut.count-1) from system profile, cluster activity,
// DDR/GPU boost, DarkParkPolicy, s2idle, and thermal guard caps.
static inline uint32_t computeTargetIndex(const Lut &lut, const DemandInput &in) {
    if (!lut.valid || lut.count < kMinLutEntries) return 0u;
    if (in.systemSleeping || in.darkPark || in.profile == Profile::Park) return 0u;

    const uint32_t maxIdx = lut.count - 1u;
    const uint32_t capIdx = thermalCapIndex(lut.count, in.missingHot, in.thermalStage, in.smoothBand);
    if (capIdx == 0u) return 0u;

    const uint32_t pR = clampPermille(in.pRatioPermille);
    const uint32_t xR = clampPermille(in.xRatioPermille);
    const uint32_t eHalf = clampPermille(in.eRatioPermille) / 2u;
    const uint32_t ddrR = clampPermille(in.ddrRatioPermille);
    const uint32_t gpuR = clampPermille(in.gpuBoostPermille);

    // Performance profile: demand-driven L3 scaling (never locks idle die to 1594 MHz).
    // - When CPU busy < 25% and GPU boost < 25%, neither ddrIdx >= 6 nor a tiny gpu_kbps > 0
    //   pins L3 to max; quiet idle (< 12% busy, no GPU load) drops cleanly to OPP0.
    // - Moderate/high active burst (P/X >= 40% busy, single P-core >= 40%, DDR idx >= 6 with
    //   CPU/GPU >= 25%, GPU >= 25%, or touch/input/storage boost) ramps to top thermally-allowed LUT.
    if (in.profile == Profile::Performance) {
        const bool ddrBurst =
            (in.hasDdrIdx && in.ddrIdx >= kPerfBurstDdrIdx) || (ddrR >= kPerfBurstDdrPermille);
        const bool gpuHeavy = (gpuR >= kPerfBurstGpuPermille);
        if (in.hasBusyPct) {
            uint8_t pxBusy = in.pBusyPct;
            if (in.xBusyPct > pxBusy) pxBusy = in.xBusyPct;
            if (in.pMaxBusyPct > pxBusy) pxBusy = in.pMaxBusyPct;
            uint8_t maxBusy = pxBusy;
            if (in.eBusyPct > maxBusy) maxBusy = in.eBusyPct;

            const bool cpuBurst =
                (in.pBusyPct >= kPerfBurstPBusyPct) ||
                (in.xBusyPct >= kPerfBurstXBusyPct) ||
                (in.pMaxBusyPct >= kPerfBurstPMaxBusyPct);
            const bool activeForBusOrGpu = (maxBusy >= kPerfLightMaxBusyPct) || gpuHeavy;
            const bool effDdrBurst = ddrBurst && activeForBusOrGpu;
            const bool effGpuBurst = (in.gpuActive && activeForBusOrGpu) || gpuHeavy;
            if (in.boostActive || cpuBurst || effDdrBurst || effGpuBurst) {
                return capIdx;
            }
            if (maxBusy < kQuietIdleMaxBusyPct && gpuR == 0u) {
                return 0u;
            }

            uint32_t cpuScale = 0u;
            if (maxBusy < kPerfLightMaxBusyPct) {
                const uint32_t pxScale = uint32_t(pxBusy) * 10u;
                const uint32_t eScale = uint32_t(in.eBusyPct) * 5u;
                cpuScale = (pxScale >= eScale) ? pxScale : eScale;
            } else {
                const uint32_t pxScale = (pxBusy >= kPerfLightMaxBusyPct)
                    ? (uint32_t(pxBusy) * 20u) : (uint32_t(pxBusy) * 10u);
                const uint32_t eScale = uint32_t(in.eBusyPct) * 5u;
                cpuScale = (pxScale >= eScale) ? pxScale : eScale;
            }
            uint32_t scale = cpuScale;
            // Only let high DDR votes pull L3 up when CPU or GPU is genuinely >= 25% busy.
            if (activeForBusOrGpu && ddrR > scale) scale = ddrR;
            if (gpuR > scale) scale = gpuR;
            if (in.compositorBusy && maxBusy >= kQuietIdleMaxBusyPct && scale < kPerfCompositorFloorPermille) {
                scale = kPerfCompositorFloorPermille;
            }
            scale = clampPermille(scale);
            uint32_t idx = (scale * maxIdx + 500u) / 1000u;
            if (idx > capIdx) idx = capIdx;
            return idx;
        }
        const bool pxHighFreq =
            (pR >= kPerfBurstRatioPermille) || (xR >= kPerfBurstRatioPermille);
        if (in.boostActive || pxHighFreq || ddrBurst || gpuHeavy) {
            return capIdx;
        }
        uint32_t scale = pR;
        if (xR > scale) scale = xR;
        if (eHalf > scale) scale = eHalf;
        if (ddrR > scale) scale = ddrR;
        if (gpuR > scale) scale = gpuR;
        if (in.compositorBusy && scale < kPerfCompositorFloorPermille) {
            scale = kPerfCompositorFloorPermille;
        }
        uint32_t idx = (scale * maxIdx + 500u) / 1000u;
        if (idx > capIdx) idx = capIdx;
        return idx;
    }

    uint8_t balMaxBusy = 0u;
    if (in.hasBusyPct) {
        balMaxBusy = in.eBusyPct;
        if (in.pBusyPct > balMaxBusy) balMaxBusy = in.pBusyPct;
        if (in.xBusyPct > balMaxBusy) balMaxBusy = in.xBusyPct;
        if (in.pMaxBusyPct > balMaxBusy) balMaxBusy = in.pMaxBusyPct;
    }
    const bool balActiveForBus = !in.hasBusyPct || (balMaxBusy >= kPerfLightMaxBusyPct) || (gpuR >= kPerfBurstGpuPermille);
    uint32_t busBoost = balActiveForBus ? ddrR : 0u;
    if (gpuR > busBoost) busBoost = gpuR;

    // Under Balanced/Battery, ramp L3 immediately to top LUT index whenever
    // P-cluster / Prime-X4 is active, high-load, or boost is active.
    if (in.profile != Profile::Low) {
        const bool pxBusy = in.hasBusyPct &&
                            (in.pBusyPct >= kPxActivePBusyPct ||
                             in.pMaxBusyPct >= kPxActivePMaxBusyPct ||
                             in.xBusyPct >= kPxActiveXBusyPct);
        const bool pxHighFreq = (pR >= kPxRampRatioPermille) || (xR >= kPxRampRatioPermille);
        if (in.boostActive || pxBusy || pxHighFreq) {
            return capIdx;
        }
        if (in.compositorBusy && (!in.hasBusyPct || balMaxBusy >= kQuietIdleMaxBusyPct) &&
            busBoost < kCompositorFloorPermille) {
            busBoost = kCompositorFloorPermille;
        }
    }

    // Smooth idle/light-load scaling: max(P ratio, X4 ratio, E ratio * 0.5, DDR/GPU boost).
    uint32_t scale = pR;
    if (xR > scale) scale = xR;
    if (eHalf > scale) scale = eHalf;
    if (busBoost > scale) scale = busBoost;

    uint32_t idx = (scale * maxIdx + 500u) / 1000u;
    if (in.profile == Profile::Low) {
        const uint32_t lowCapIdx = (maxIdx * kLowProfileCapPct) / 100u;
        if (idx > lowCapIdx) idx = lowCapIdx;
    }
    if (idx > capIdx) idx = capIdx;
    return idx;
}

// Stateful L3 EPSS controller with last-written index caching (suppressing redundant MMIO writes)
// and explicit s2idle sleep/resume hooks.
struct Controller {
    Lut lut{};
    bool cacheValid = false;
    uint32_t lastIdx = 0u;
    uint32_t bootIdx = 0u;
    uint64_t writes = 0ull;
    uint64_t skips = 0ull;

    bool ready() const { return lut.valid && lut.count >= kMinLutEntries; }

    uint32_t currentIdx() const { return ready() ? lastIdx : 0u; }
    uint32_t currentKhz() const { return ready() ? lut.freqKhzAt(lastIdx) : 0u; }
    uint32_t currentMhz() const { return ready() ? lut.freqMhzAt(lastIdx) : 0u; }
    uint32_t maxMhz() const { return ready() ? lut.maxMhz() : 0u; }
    uint32_t minMhz() const { return ready() ? lut.minMhz() : 0u; }

    void reset() {
        lut = Lut{};
        cacheValid = false;
        lastIdx = 0u;
        bootIdx = 0u;
        writes = 0ull;
        skips = 0ull;
    }

    template <typename ReadOffsetFn>
    bool init(ReadOffsetFn &&readOffset32) {
        reset();
        lut = parseLut(readOffset32);
        if (!lut.valid) {
            return false;
        }
        const uint32_t rawVote = readOffset32(kVoteOffset) & 0xffu;
        bootIdx = (rawVote < lut.count) ? rawVote : 0u;
        lastIdx = bootIdx;
        // Leave cacheValid=false so the first policy update commits cleanly to hardware.
        cacheValid = false;
        return true;
    }

    void invalidateCache() {
        cacheValid = false;
    }

    // Write target LUT index to 0x17d90090 unless cached at the same index (and !forceWrite).
    // Returns true if an MMIO write was emitted.
    template <typename WriteOffsetFn>
    bool applyIndex(uint32_t idx, WriteOffsetFn &&writeOffset32, bool forceWrite = false) {
        if (!ready()) return false;
        if (idx >= lut.count) idx = lut.count - 1u;
        if (!forceWrite && cacheValid && idx == lastIdx) {
            ++skips;
            return false;
        }
        writeOffset32(kVoteOffset, idx);
        lastIdx = idx;
        cacheValid = true;
        ++writes;
        return true;
    }

    template <typename WriteOffsetFn>
    bool update(const DemandInput &in, WriteOffsetFn &&writeOffset32, bool forceWrite = false) {
        if (!ready()) return false;
        const uint32_t targetIdx = computeTargetIndex(lut, in);
        return applyIndex(targetIdx, writeOffset32, forceWrite);
    }

    // Park L3 to OPP0 before s2idle and invalidate cache so resume unconditionally restores hardware.
    template <typename WriteOffsetFn>
    bool parkForSleep(WriteOffsetFn &&writeOffset32) {
        if (!ready()) return false;
        const bool wrote = applyIndex(0u, writeOffset32, false);
        cacheValid = false;
        return wrote;
    }

    // Mark hardware register state potentially lost across s2idle so next update() re-writes MMIO.
    void onResume() {
        cacheValid = false;
    }
};

} // namespace muyu_l3
